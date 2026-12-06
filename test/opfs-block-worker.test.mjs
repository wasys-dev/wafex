// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

function setupMockWorkerEnv({
  totalBytes = 131072,
  initialSize = totalBytes,
  writeOverride = null,
  readOverride = null,
  asyncDelayMs = 0,
} = {}) {
  const backing = new Uint8Array(totalBytes);
  let currentSize = initialSize;
  const replies = [];
  const events = [];
  const readBuffers = [];

  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;

  globalThis.self = {
    postMessage(msg, transfer) {
      replies.push({ msg, transferCount: Array.isArray(transfer) ? transfer.length : 0 });
    },
  };

  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      storage: {
        async getDirectory() {
          if (asyncDelayMs > 0) {
            await new Promise((r) => setTimeout(r, asyncDelayMs));
          }
          return {
            async getFileHandle(name) {
              events.push(["getFileHandle", name]);
              return {
                async createSyncAccessHandle() {
                  return {
                    getSize() {
                      return currentSize;
                    },
                    truncate(sz) {
                      events.push(["truncate", sz]);
                      currentSize = sz;
                    },
                    read(buf, { at }) {
                      readBuffers.push(buf.buffer);
                      if (readOverride) return readOverride(buf, at, backing);
                      if (at < 0 || at + buf.byteLength > currentSize) {
                        throw new RangeError(`read out of bounds: at=${at}, len=${buf.byteLength}`);
                      }
                      const slice = backing.subarray(at, at + buf.byteLength);
                      buf.set(slice, 0);
                      return slice.byteLength;
                    },
                    write(buf, { at }) {
                      if (writeOverride) return writeOverride(buf, at, backing);
                      if (at < 0 || at + buf.byteLength > currentSize) {
                        throw new RangeError(`write out of bounds: at=${at}, len=${buf.byteLength}`);
                      }
                      backing.set(buf, at);
                      return buf.byteLength;
                    },
                    flush() {
                      events.push(["flush"]);
                    },
                    close() {
                      events.push(["close"]);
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

  const restore = () => {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  };

  return { backing, replies, events, readBuffers, restore };
}

test("OpfsBlockWorker open validation, reset truncation, not-open guards, and unsupported op", async () => {
  const env = setupMockWorkerEnv({ totalBytes: 8192, initialSize: 4096 });
  try {
    const { handleOpfsWorkerMessage } = await import("../runtime/private-display/OpfsBlockWorker.js?t1=1");

    // Operations before open must fail cleanly
    await handleOpfsWorkerMessage({ id: 1, op: "read", offset: 0, length: 64 });
    await handleOpfsWorkerMessage({ id: 2, op: "write", offset: 0, buffer: new ArrayBuffer(8) });
    await handleOpfsWorkerMessage({ id: 3, op: "flush" });
    await handleOpfsWorkerMessage({ id: 4, op: "close" });
    for (let i = 0; i < 3; i++) {
      assert.equal(env.replies[i].msg.ok, false);
      assert.match(env.replies[i].msg.error, /not open/);
    }
    assert.equal(env.replies[3].msg.ok, true);

    // Invalid totalBytes rejected
    await handleOpfsWorkerMessage({ id: 5, op: "open", totalBytes: 0 });
    await handleOpfsWorkerMessage({ id: 6, op: "open", totalBytes: -1024 });
    await handleOpfsWorkerMessage({ id: 7, op: "open", totalBytes: 1.5 });
    for (let i = 4; i < 7; i++) {
      assert.equal(env.replies[i].msg.ok, false);
      assert.match(env.replies[i].msg.error, /positive totalBytes/);
    }

    // Open with size mismatch triggers needsSeed=true and truncate(8192)
    await handleOpfsWorkerMessage({ id: 8, op: "open", name: "disk.img", totalBytes: 8192, reset: false });
    assert.equal(env.replies[7].msg.ok, true);
    assert.equal(env.replies[7].msg.existingSize, 4096);
    assert.equal(env.replies[7].msg.needsSeed, true);
    assert.deepEqual(
      env.events.filter((e) => e[0] === "truncate"),
      [["truncate", 8192]],
    );

    // Unsupported op after open
    await handleOpfsWorkerMessage({ id: 9, op: "bogus" });
    assert.equal(env.replies[8].msg.ok, false);
    assert.match(env.replies[8].msg.error, /Unsupported OpfsBlockWorker op: bogus/);

    await handleOpfsWorkerMessage({ id: 10, op: "close" });
    assert.equal(env.replies[9].msg.ok, true);

    // Reset=true when existingSize > 0 truncates to 0 then totalBytes
    env.events.length = 0;
    await handleOpfsWorkerMessage({ id: 11, op: "open", name: "disk.img", totalBytes: 8192, reset: true });
    assert.equal(env.replies[10].msg.ok, true);
    assert.equal(env.replies[10].msg.needsSeed, true);
    assert.deepEqual(
      env.events.filter((e) => e[0] === "truncate"),
      [
        ["truncate", 0],
        ["truncate", 8192],
      ],
    );

    await handleOpfsWorkerMessage({ id: 12, op: "close" });
  } finally {
    env.restore();
  }
});

test("OpfsBlockWorker partial-sector read/write, scratch reuse/growth, and out-of-bounds rejection", async () => {
  const env = setupMockWorkerEnv({ totalBytes: 131072, initialSize: 131072 });
  try {
    const { handleOpfsWorkerMessage } = await import("../runtime/private-display/OpfsBlockWorker.js?t2=1");
    await handleOpfsWorkerMessage({ id: 1, op: "open", name: "partial.img", totalBytes: 131072, reset: false });

    // 0-byte read uses EMPTY_U8 without growing scratch
    await handleOpfsWorkerMessage({ id: 2, op: "read", offset: 0, length: 0 });
    assert.equal(env.replies[1].msg.ok, true);
    assert.equal(env.replies[1].msg.bytesRead, 0);
    assert.equal(new Uint8Array(env.replies[1].msg.buffer).byteLength, 0);

    // Partial-sector unaligned writes (Uint8Array and ArrayBuffer)
    const p1 = new Uint8Array([0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77]);
    const p2 = new Uint8Array(500);
    for (let i = 0; i < p2.byteLength; i++) p2[i] = (i * 7 + 3) & 0xff;
    await handleOpfsWorkerMessage({ id: 3, op: "write", offset: 13, buffer: p1 });
    await handleOpfsWorkerMessage({ id: 4, op: "write", offset: 517, buffer: p2.buffer });
    await handleOpfsWorkerMessage({ id: 5, op: "flush" });

    // Read back partial-sector spans (reuses initial 64 KiB scratch buffer)
    await handleOpfsWorkerMessage({ id: 6, op: "read", offset: 13, length: 7 });
    await handleOpfsWorkerMessage({ id: 7, op: "read", offset: 517, length: 500 });
    // Read > 64 KiB grows scratch buffer
    await handleOpfsWorkerMessage({ id: 8, op: "read", offset: 0, length: 131072 });

    assert.deepEqual(Array.from(new Uint8Array(env.replies[5].msg.buffer)), Array.from(p1));
    assert.deepEqual(Array.from(new Uint8Array(env.replies[6].msg.buffer)), Array.from(p2));
    assert.equal(new Uint8Array(env.replies[7].msg.buffer).byteLength, 131072);
    assert.equal(env.readBuffers.length, 3);
    assert.equal(env.readBuffers[0], env.readBuffers[1]);
    assert.notEqual(env.readBuffers[2], env.readBuffers[0]);

    // Out-of-bounds read and write rejected cleanly without corrupting handle
    await handleOpfsWorkerMessage({ id: 9, op: "read", offset: 131000, length: 256 });
    await handleOpfsWorkerMessage({ id: 10, op: "write", offset: 131000, buffer: new Uint8Array(256) });
    assert.equal(env.replies[8].msg.ok, false);
    assert.match(env.replies[8].msg.error, /out of bounds/);
    assert.equal(env.replies[9].msg.ok, false);
    assert.match(env.replies[9].msg.error, /out of bounds/);

    // Subsequent read still succeeds
    await handleOpfsWorkerMessage({ id: 11, op: "read", offset: 13, length: 7 });
    assert.equal(env.replies[10].msg.ok, true);
    assert.deepEqual(Array.from(new Uint8Array(env.replies[10].msg.buffer)), Array.from(p1));

    await handleOpfsWorkerMessage({ id: 12, op: "close" });
    assert.equal(env.events[env.events.length - 1][0], "close");
  } finally {
    env.restore();
  }
});

test("OpfsBlockWorker decodes short writes and negative/unsigned FILE_ERROR codes", async () => {
  let nextWriteRet = null;
  const env = setupMockWorkerEnv({
    totalBytes: 4096,
    writeOverride: () => nextWriteRet,
  });
  try {
    const { handleOpfsWorkerMessage } = await import("../runtime/private-display/OpfsBlockWorker.js?t3=1");
    await handleOpfsWorkerMessage({ id: 1, op: "open", totalBytes: 4096, reset: false });

    nextWriteRet = 4;
    await handleOpfsWorkerMessage({ id: 2, op: "write", offset: 0, buffer: new Uint8Array(16) });
    assert.equal(env.replies[1].msg.ok, false);
    assert.match(env.replies[1].msg.error, /short write at 0: wrote 4 of 16 bytes/);

    nextWriteRet = 0xfffffff8; // FILE_ERROR_NO_SPACE (-8)
    await handleOpfsWorkerMessage({ id: 3, op: "write", offset: 64, buffer: new Uint8Array(16) });
    assert.equal(env.replies[2].msg.ok, false);
    assert.match(env.replies[2].msg.error, /FILE_ERROR_NO_SPACE/);

    nextWriteRet = -16; // FILE_ERROR_IO
    await handleOpfsWorkerMessage({ id: 4, op: "write", offset: 128, buffer: new Uint8Array(16) });
    assert.equal(env.replies[3].msg.ok, false);
    assert.match(env.replies[3].msg.error, /FILE_ERROR_IO/);

    await handleOpfsWorkerMessage({ id: 5, op: "close" });
  } finally {
    env.restore();
  }
});

test("OpfsBlockWorker onmessage serializes >36 pipelined RPCs in FIFO order and ignores invalid events", async () => {
  const env = setupMockWorkerEnv({ totalBytes: 8192, asyncDelayMs: 5 });
  try {
    await import("../runtime/private-display/OpfsBlockWorker.js?t4=1");
    const scope = globalThis.self;

    // Invalid events ignored cleanly
    scope.onmessage(null);
    scope.onmessage({ data: null });
    scope.onmessage({ data: "not-an-object" });

    // Queue open + 36 writes + 1 read + flush + close concurrently while open is pending
    scope.onmessage({ data: { id: 0, op: "open", name: "fifo.img", totalBytes: 8192, reset: false } });
    for (let i = 1; i <= 36; i++) {
      scope.onmessage({
        data: { id: i, op: "write", offset: i * 16, buffer: new Uint8Array([i & 0xff, (i + 1) & 0xff]) },
      });
    }
    scope.onmessage({ data: { id: 37, op: "read", offset: 36 * 16, length: 2 } });
    scope.onmessage({ data: { id: 38, op: "flush" } });
    scope.onmessage({ data: { id: 39, op: "close" } });

    for (let t = 0; t < 40 && env.replies.length < 40; t++) {
      await new Promise((r) => setTimeout(r, 5));
    }

    assert.equal(env.replies.length, 40);
    for (let i = 0; i < 40; i++) {
      assert.equal(env.replies[i].msg.id, i);
      assert.equal(env.replies[i].msg.ok, true);
    }
    assert.deepEqual(Array.from(new Uint8Array(env.replies[37].msg.buffer)), [36, 37]);
  } finally {
    env.restore();
  }
});

test("OpfsBlockWorker deferFinalize keeps size != totalBytes until finalizeSeed and abortSeed truncates+closes", async () => {
  const DISK_BYTES = 8 * 1024 * 1024;
  let backing = new Uint8Array(0);
  let openHandles = 0;
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const replies = [];
  globalThis.self = {
    postMessage: (msg) => replies.push(msg),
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

  try {
    const { handleOpfsWorkerMessage } = await import("../runtime/private-display/OpfsBlockWorker.js?t5=1");
    // 1. Open with deferFinalize -> does not expand to 8 MiB upfront; abortSeed truncates to 0 and closes
    await handleOpfsWorkerMessage({
      id: 1,
      op: "open",
      name: "seed-abort.img",
      totalBytes: DISK_BYTES,
      reset: false,
      deferFinalize: true,
    });
    assert.equal(replies[0].needsSeed, true);
    assert.equal(backing.byteLength, 0);
    await handleOpfsWorkerMessage({ id: 2, op: "write", offset: 0, buffer: new Uint8Array(4096).fill(1).buffer });
    assert.notEqual(backing.byteLength, DISK_BYTES);
    await handleOpfsWorkerMessage({ id: 3, op: "abortSeed" });
    assert.equal(replies[2].ok, true);
    assert.equal(openHandles, 0);
    assert.equal(backing.byteLength, 0);

    // 2. Reopen, write chunk 2, finalizeSeed -> expands to 8 MiB, subsequent open has needsSeed=false
    await handleOpfsWorkerMessage({
      id: 4,
      op: "open",
      name: "seed-abort.img",
      totalBytes: DISK_BYTES,
      reset: false,
      deferFinalize: true,
    });
    assert.equal(replies[3].needsSeed, true);
    await handleOpfsWorkerMessage({
      id: 5,
      op: "write",
      offset: 4 * 1024 * 1024,
      buffer: new Uint8Array(4096).fill(2).buffer,
    });
    await handleOpfsWorkerMessage({ id: 6, op: "finalizeSeed", totalBytes: DISK_BYTES });
    assert.equal(replies[5].ok, true);
    assert.equal(backing.byteLength, DISK_BYTES);
    await handleOpfsWorkerMessage({ id: 7, op: "close" });

    await handleOpfsWorkerMessage({
      id: 8,
      op: "open",
      name: "seed-abort.img",
      totalBytes: DISK_BYTES,
      reset: false,
      deferFinalize: true,
    });
    assert.equal(replies[7].needsSeed, false);
    await handleOpfsWorkerMessage({ id: 9, op: "close" });
    assert.equal(openHandles, 0);
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("OpfsBlockWorker handles transient open retry, reopen cleanup, and close cleanup", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  let openHandles = 0;
  let createCalls = 0;
  let throwTruncate = false;
  const replies = [];
  let backing = new Uint8Array(0);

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
                  createCalls += 1;
                  if (createCalls === 2) {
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
                      if (throwTruncate) throw new Error("truncate failed");
                      backing = new Uint8Array(sz);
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
        },
      },
    },
  });

  try {
    const { handleOpfsWorkerMessage } = await import("../runtime/private-display/OpfsBlockWorker.js?t_reopen=1");

    // 1. Failed open after createSyncAccessHandle must close handle cleanly
    throwTruncate = true;
    await handleOpfsWorkerMessage({ id: 1, op: "open", name: "fail-open.img", totalBytes: 4096 });
    assert.equal(replies.at(-1).ok, false);
    assert.match(replies.at(-1).error, /truncate failed/);
    assert.equal(openHandles, 0);

    // 2. Subsequent open retries transient NoModificationAllowedError and succeeds
    throwTruncate = false;
    await handleOpfsWorkerMessage({ id: 2, op: "open", name: "fail-open.img", totalBytes: 4096 });
    assert.equal(replies.at(-1).ok, true);
    assert.equal(openHandles, 1);
    assert.equal(createCalls, 3);

    // 3. Reopen without explicit close cleans up previous handle first
    await handleOpfsWorkerMessage({ id: 3, op: "open", name: "fail-open.img", totalBytes: 4096 });
    assert.equal(replies.at(-1).ok, true);
    assert.equal(openHandles, 1);

    await handleOpfsWorkerMessage({ id: 4, op: "close" });
    assert.equal(replies.at(-1).ok, true);
    assert.equal(openHandles, 0);

    // 4. Second close after already closed is idempotent
    await handleOpfsWorkerMessage({ id: 5, op: "close" });
    assert.equal(replies.at(-1).ok, true);
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});


test("OpfsBlockWorker persists <name>.meta with CRC-32, restores uid/writeGeneration on reopen, and handles get_snapshot_state/seal_snapshot", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const files = new Map();
  const replies = [];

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
            async getFileHandle(name, opts = {}) {
              if (!files.has(name)) {
                if (!opts.create) {
                  throw new Error(`NotFoundError: ${name}`);
                }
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
                    async truncate(sz) {
                      const next = new Uint8Array(sz);
                      next.set(pending.subarray(0, Math.min(pending.byteLength, sz)), 0);
                      pending = next;
                    },
                    async write(data) {
                      const bytes =
                        typeof data === "string"
                          ? new TextEncoder().encode(data)
                          : new Uint8Array(data);
                      pending = bytes;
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

  try {
    const { handleOpfsWorkerMessage } = await import(
      `../runtime/private-display/OpfsBlockWorker.js?meta=${Date.now()}`
    );

    // 1. Open with explicit uid, write, seal_snapshot -> persists disk.img.meta with CRC-32
    await handleOpfsWorkerMessage({
      id: 1,
      op: "open",
      name: "disk.img",
      totalBytes: 8192,
      sparse: true,
      uid: "worker-uid-200",
    });
    assert.equal(replies.at(-1).uid, "worker-uid-200");
    assert.equal(replies.at(-1).writeGeneration, 0);

    await handleOpfsWorkerMessage({
      id: 2,
      op: "write",
      offset: 0,
      buffer: new Uint8Array(512).fill(0x5a).buffer,
    });
    await handleOpfsWorkerMessage({ id: 3, op: "seal_snapshot" });
    assert.deepEqual(
      {
        ok: replies.at(-1).ok,
        uid: replies.at(-1).uid,
        writeGeneration: replies.at(-1).writeGeneration,
        totalBytes: replies.at(-1).totalBytes,
      },
      { ok: true, uid: "worker-uid-200", writeGeneration: 0, totalBytes: 8192 },
    );

    // 2. Write after seal_snapshot increments writeGeneration to 1, flush updates .meta
    await handleOpfsWorkerMessage({
      id: 4,
      op: "write",
      offset: 512,
      buffer: new Uint8Array(512).fill(0x7b).buffer,
    });
    assert.equal(replies.at(-1).writeGeneration, 1);

    await handleOpfsWorkerMessage({ id: 5, op: "get_snapshot_state" });
    assert.deepEqual(
      {
        uid: replies.at(-1).uid,
        writeGeneration: replies.at(-1).writeGeneration,
        totalBytes: replies.at(-1).totalBytes,
        dirtySinceFlush: replies.at(-1).dirtySinceFlush,
        sealed: replies.at(-1).sealed,
      },
      {
        uid: "worker-uid-200",
        writeGeneration: 1,
        totalBytes: 8192,
        dirtySinceFlush: true,
        sealed: false,
      },
    );

    await handleOpfsWorkerMessage({ id: 6, op: "flush" });
    await handleOpfsWorkerMessage({ id: 7, op: "close" });

    const metaJson = JSON.parse(new TextDecoder().decode(files.get("disk.img.meta")));
    assert.equal(metaJson.uid, "worker-uid-200");
    assert.equal(metaJson.writeGeneration, 1);
    assert.equal(metaJson.totalBytes, 8192);
    assert.equal(typeof metaJson.crc32, "number");

    // 3. Reopen restores uid & writeGeneration=1 from disk.img.meta
    await handleOpfsWorkerMessage({
      id: 8,
      op: "open",
      name: "disk.img",
      totalBytes: 8192,
      sparse: true,
    });
    assert.equal(replies.at(-1).uid, "worker-uid-200");
    assert.equal(replies.at(-1).writeGeneration, 1);
    await handleOpfsWorkerMessage({ id: 9, op: "close" });

    // 4. Corrupt CRC-32 in .meta falls back cleanly to writeGeneration=0
    metaJson.crc32 = (metaJson.crc32 ^ 0xff) >>> 0;
    files.set("disk.img.meta", new TextEncoder().encode(JSON.stringify(metaJson)));
    await handleOpfsWorkerMessage({
      id: 10,
      op: "open",
      name: "disk.img",
      totalBytes: 8192,
      sparse: true,
    });
    assert.equal(replies.at(-1).ok, true);
    assert.equal(replies.at(-1).writeGeneration, 0);
    await handleOpfsWorkerMessage({ id: 11, op: "close" });
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});


test("OpfsBlockWorker zero-length write does not bump diskWriteGeneration, clear diskSealed, or set metaDirty", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const files = new Map();
  const replies = [];
  let syncWriteCalls = 0;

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
                      syncWriteCalls += 1;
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

  try {
    const { handleOpfsWorkerMessage } = await import(
      `../runtime/private-display/OpfsBlockWorker.js?zerowrite=${Date.now()}`
    );

    await handleOpfsWorkerMessage({
      id: 1,
      op: "open",
      name: "zero.img",
      totalBytes: 4096,
      sparse: true,
      uid: "zero-uid-201b",
    });
    await handleOpfsWorkerMessage({ id: 2, op: "seal_snapshot" });
    assert.equal(replies.at(-1).writeGeneration, 0);

    // Zero-length write skips syncHandle.write and preserves sealed=true, writeGeneration=0, dirtySinceFlush=false
    await handleOpfsWorkerMessage({
      id: 3,
      op: "write",
      offset: 0,
      buffer: new ArrayBuffer(0),
    });
    assert.equal(syncWriteCalls, 0);
    assert.equal(replies.at(-1).bytesWritten, 0);
    assert.equal(replies.at(-1).writeGeneration, 0);

    await handleOpfsWorkerMessage({ id: 4, op: "get_snapshot_state" });
    assert.equal(replies.at(-1).writeGeneration, 0);
    assert.equal(replies.at(-1).sealed, true);
    assert.equal(replies.at(-1).dirtySinceFlush, false);

    // Flush on clean handle skips flush
    await handleOpfsWorkerMessage({ id: 5, op: "flush" });
    assert.equal(replies.at(-1).skipped, true);

    await handleOpfsWorkerMessage({ id: 6, op: "close" });
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("OpfsBlockWorker skips redundant all-zero writes on known-zero pages and tracks dirtying/re-zeroing", async () => {
  const files = new Map();
  let syncWriteCalls = 0;
  const replies = [];
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;

  globalThis.self = {
    postMessage: (msg) => replies.push(msg),
  };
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

  try {
    const { handleOpfsWorkerMessage } = await import(
      `../runtime/private-display/OpfsBlockWorker.js?sparsezero=${Date.now()}`
    );

    await handleOpfsWorkerMessage({
      id: 1,
      op: "open",
      name: "sparse-zero.img",
      totalBytes: 8192,
      sparse: true,
      reset: true,
      uid: "sparse-zero-uid",
    });
    await handleOpfsWorkerMessage({ id: 2, op: "seal_snapshot" });

    // 1. All-zero write to known-zero page skips syncHandle.write()
    await handleOpfsWorkerMessage({
      id: 3,
      op: "write",
      offset: 0,
      buffer: new Uint8Array(4096),
    });
    assert.equal(syncWriteCalls, 0);
    assert.equal(replies.at(-1).bytesWritten, 4096);
    assert.equal(replies.at(-1).skippedZeroWrite, true);

    await handleOpfsWorkerMessage({ id: 4, op: "get_snapshot_state" });
    assert.equal(replies.at(-1).skippedZeroWrites, 1);
    assert.equal(replies.at(-1).dirtySinceFlush, false);
    assert.equal(replies.at(-1).sealed, true);

    // 2. Non-zero write calls syncHandle.write() and clears known-zero bit for page 0
    const nonZero = new Uint8Array(4096);
    nonZero[123] = 0x5a;
    await handleOpfsWorkerMessage({
      id: 5,
      op: "write",
      offset: 0,
      buffer: nonZero,
    });
    assert.equal(syncWriteCalls, 1);
    assert.equal(replies.at(-1).skippedZeroWrite, undefined);

    await handleOpfsWorkerMessage({ id: 6, op: "get_snapshot_state" });
    assert.equal(replies.at(-1).dirtySinceFlush, true);
    assert.equal(replies.at(-1).sealed, false);

    // 3. Subsequent all-zero write to page 0 must call syncHandle.write() and re-mark page 0 known-zero
    await handleOpfsWorkerMessage({
      id: 7,
      op: "write",
      offset: 0,
      buffer: new Uint8Array(4096),
    });
    assert.equal(syncWriteCalls, 2);
    assert.equal(replies.at(-1).skippedZeroWrite, undefined);

    // 4. Next all-zero write to page 0 skips syncHandle.write() again
    await handleOpfsWorkerMessage({
      id: 8,
      op: "write",
      offset: 0,
      buffer: new Uint8Array(4096),
    });
    assert.equal(syncWriteCalls, 2);
    assert.equal(replies.at(-1).skippedZeroWrite, true);

    await handleOpfsWorkerMessage({ id: 9, op: "get_snapshot_state" });
    assert.equal(replies.at(-1).skippedZeroWrites, 2);

    await handleOpfsWorkerMessage({ id: 10, op: "close" });
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("OpfsBlockWorker read skips syncHandle.read() on knownZeroPages and detects non-zero tail bytes", async () => {
  const files = new Map();
  let syncReadCalls = 0;
  let syncWriteCalls = 0;
  const replies = [];
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;

  globalThis.self = {
    postMessage: (msg) => replies.push(msg),
  };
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
                      syncReadCalls += 1;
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

  try {
    const { handleOpfsWorkerMessage } = await import(
      `../runtime/private-display/OpfsBlockWorker.js?zeroread=${Date.now()}`
    );

    await handleOpfsWorkerMessage({
      id: 1,
      op: "open",
      name: "zero-read.img",
      totalBytes: 8192,
      sparse: true,
      reset: true,
    });

    // 1. Read from known-zero page skips syncHandle.read()
    await handleOpfsWorkerMessage({ id: 2, op: "read", offset: 0, length: 4096 });
    assert.equal(syncReadCalls, 0);
    assert.equal(replies.at(-1).skippedZeroRead, true);
    assert.equal(new Uint8Array(replies.at(-1).buffer).every((b) => b === 0), true);

    // 2. Write with non-zero tail byte (unaligned length 7) must NOT be treated as all-zero
    const tailNonZero = new Uint8Array(7);
    tailNonZero[6] = 0x9e;
    await handleOpfsWorkerMessage({ id: 3, op: "write", offset: 0, buffer: tailNonZero });
    assert.equal(syncWriteCalls, 1);

    // 3. Reading page 0 now hits syncHandle.read() and returns the tail byte
    await handleOpfsWorkerMessage({ id: 4, op: "read", offset: 0, length: 16 });
    assert.equal(syncReadCalls, 1);
    assert.equal(replies.at(-1).skippedZeroRead, undefined);
    assert.equal(new Uint8Array(replies.at(-1).buffer)[6], 0x9e);

    await handleOpfsWorkerMessage({ id: 5, op: "close" });
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("OpfsBlockWorker drainPendingQueue compacts without splice across >36 pipelined RPCs", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origSplice = Array.prototype.splice;
  const replies = [];
  let spliceCalls = 0;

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
          throw new Error("unexpected getDirectory");
        },
      },
    },
  });

  try {
    await import(
      `../runtime/private-display/OpfsBlockWorker.js?queuecompact=${Date.now()}`
    );
    Array.prototype.splice = function (...args) {
      spliceCalls += 1;
      return origSplice.apply(this, args);
    };

    const totalMsgs = 40;
    for (let i = 1; i <= totalMsgs; i += 1) {
      globalThis.self.onmessage({ data: { id: i, op: "unknown-op" } });
    }
    await new Promise((resolve) => setTimeout(resolve, 20));

    assert.equal(replies.length, totalMsgs);
    assert.equal(spliceCalls, 0);
    for (let i = 0; i < totalMsgs; i += 1) {
      assert.equal(replies[i].id, i + 1);
      assert.equal(replies[i].ok, false);
    }
  } finally {
    Array.prototype.splice = origSplice;
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("OpfsBlockWorker propagates negative/unsigned FILE_ERROR on read and rolls back failed open", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const replies = [];
  let readReturn = -16; // FILE_ERROR_IO
  let failGetSize = false;
  let closedCount = 0;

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
            async getFileHandle(name) {
              if (name.endsWith(".meta")) {
                throw new Error("no meta");
              }
              return {
                async createSyncAccessHandle() {
                  return {
                    getSize() {
                      if (failGetSize) throw new Error("getSize boom");
                      return 4096;
                    },
                    truncate() {},
                    read() {
                      return readReturn;
                    },
                    write(buf) {
                      return buf.byteLength;
                    },
                    flush() {},
                    close() {
                      closedCount += 1;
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

  try {
    const { handleOpfsWorkerMessage } = await import(
      `../runtime/private-display/OpfsBlockWorker.js?readerr=${Date.now()}`
    );

    // Failed open rolls back and leaves handle closed
    failGetSize = true;
    await handleOpfsWorkerMessage({ id: 1, op: "open", name: "err.img", totalBytes: 4096, sparse: true });
    assert.equal(replies.at(-1).ok, false);
    assert.match(replies.at(-1).error, /getSize boom/);
    assert.equal(closedCount, 1);

    await handleOpfsWorkerMessage({ id: 2, op: "read", offset: 0, length: 512 });
    assert.equal(replies.at(-1).ok, false);
    assert.match(replies.at(-1).error, /not open/);

    // Successful open, then negative (-16) and unsigned (0xfffffff0) read error propagation
    failGetSize = false;
    await handleOpfsWorkerMessage({ id: 3, op: "open", name: "err.img", totalBytes: 4096, sparse: true });
    assert.equal(replies.at(-1).ok, true);

    readReturn = -16;
    await handleOpfsWorkerMessage({ id: 4, op: "read", offset: 0, length: 512 });
    assert.equal(replies.at(-1).ok, false);
    assert.match(replies.at(-1).error, /FILE_ERROR_IO/);

    readReturn = 0xfffffff0;
    await handleOpfsWorkerMessage({ id: 5, op: "read", offset: 0, length: 512 });
    assert.equal(replies.at(-1).ok, false);
    assert.match(replies.at(-1).error, /FILE_ERROR_IO/);

    await handleOpfsWorkerMessage({ id: 6, op: "close" });
    assert.equal(replies.at(-1).ok, true);
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("OpfsBlockWorker flush with finalizeTotalBytes truncates+flushes when clean and skips redundant flush when matching", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const replies = [];
  let currentSize = 1024;
  let flushCalls = 0;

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
            async getFileHandle(name) {
              if (name.endsWith(".meta")) {
                throw new Error("no meta");
              }
              return {
                async createSyncAccessHandle() {
                  return {
                    getSize: () => currentSize,
                    truncate(sz) {
                      currentSize = sz;
                    },
                    read() {
                      return 0;
                    },
                    write(buf) {
                      return buf.byteLength;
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
        },
      },
    },
  });

  try {
    const { handleOpfsWorkerMessage } = await import(
      `../runtime/private-display/OpfsBlockWorker.js?flushtrunc=${Date.now()}`
    );

    await handleOpfsWorkerMessage({
      id: 1,
      op: "open",
      name: "flush-trunc.img",
      totalBytes: 4096,
      sparse: true,
      deferFinalize: true,
    });
    const flushesAfterOpen = flushCalls;

    // Clean flush with finalizeTotalBytes != currentSize -> truncates and flushes (skipped: false)
    await handleOpfsWorkerMessage({ id: 2, op: "flush", finalizeTotalBytes: 4096 });
    assert.equal(replies.at(-1).ok, true);
    assert.equal(replies.at(-1).skipped, false);
    assert.equal(currentSize, 4096);
    assert.equal(flushCalls, flushesAfterOpen + 1);

    // Second flush with matching size and clean handle -> skipped: true
    await handleOpfsWorkerMessage({ id: 3, op: "flush", finalizeTotalBytes: 4096 });
    assert.equal(replies.at(-1).ok, true);
    assert.equal(replies.at(-1).skipped, true);
    assert.equal(flushCalls, flushesAfterOpen + 1);

    await handleOpfsWorkerMessage({ id: 4, op: "close" });
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("OpfsBlockWorker resets snapshot and scratch state cleanly across close and abortSeed rounds", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const replies = [];
  let currentSize = 8192;
  const backing = new Uint8Array(8192).fill(0x33);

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
                    getSize: () => currentSize,
                    truncate(sz) {
                      currentSize = sz;
                    },
                    read(dst, { at = 0 } = {}) {
                      const len = Math.min(dst.byteLength, Math.max(0, currentSize - at));
                      dst.set(backing.subarray(at, at + len));
                      return len;
                    },
                    write(src, { at = 0 } = {}) {
                      backing.set(src, at);
                      currentSize = Math.max(currentSize, at + src.byteLength);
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

  try {
    const { handleOpfsWorkerMessage } = await import(
      `../runtime/private-display/OpfsBlockWorker.js?roundreset=${Date.now()}`
    );

    await handleOpfsWorkerMessage({ id: 1, op: "open", name: "round.img", totalBytes: 8192 });
    await handleOpfsWorkerMessage({ id: 2, op: "read", offset: 0, length: 4096 });
    assert.equal(replies.at(-1).ok, true);
    assert.equal(replies.at(-1).bytesRead, 4096);
    await handleOpfsWorkerMessage({ id: 3, op: "close" });
    assert.equal(replies.at(-1).ok, true);

    // Reopen with deferFinalize and abortSeed -> state must be cleared again
    await handleOpfsWorkerMessage({
      id: 4,
      op: "open",
      name: "round.img",
      totalBytes: 8192,
      reset: true,
      deferFinalize: true,
    });
    assert.equal(replies.at(-1).ok, true);
    await handleOpfsWorkerMessage({ id: 5, op: "abortSeed" });
    assert.equal(replies.at(-1).ok, true);
    assert.equal(currentSize, 0);

    // Operations after abortSeed must fail as not open
    await handleOpfsWorkerMessage({ id: 6, op: "get_snapshot_state" });
    assert.equal(replies.at(-1).ok, false);
    assert.match(replies.at(-1).error, /not open/);
  } finally {
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});

test("OpfsBlockWorker write checks zero pages without Uint32Array allocations on aligned/unaligned/tail chunks", async () => {
  const origSelf = globalThis.self;
  const origNav = globalThis.navigator;
  const origUint32Array = globalThis.Uint32Array;
  const replies = [];
  const backing = new Uint8Array(16384);
  let currentSize = 0;
  let syncWriteCalls = 0;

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
                    getSize: () => currentSize,
                    truncate(sz) {
                      currentSize = sz;
                    },
                    read(dst, { at = 0 } = {}) {
                      const len = Math.min(dst.byteLength, Math.max(0, currentSize - at));
                      dst.set(backing.subarray(at, at + len));
                      return len;
                    },
                    write(src, { at = 0 } = {}) {
                      syncWriteCalls += 1;
                      backing.set(src, at);
                      currentSize = Math.max(currentSize, at + src.byteLength);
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

  let uint32AllocCount = 0;
  globalThis.Uint32Array = new Proxy(origUint32Array, {
    construct(target, args, newTarget) {
      uint32AllocCount += 1;
      return Reflect.construct(target, args, newTarget);
    },
  });

  try {
    const { handleOpfsWorkerMessage } = await import(
      `../runtime/private-display/OpfsBlockWorker.js?zeroalloc=${Date.now()}`
    );

    await handleOpfsWorkerMessage({
      id: 1,
      op: "open",
      name: "zero-alloc.img",
      totalBytes: 16384,
      reset: true,
    });
    assert.equal(replies.at(-1).ok, true);

    const alignedZero = new Uint8Array(4096);
    const unalignedPool = new Uint8Array(4101);
    const unalignedZero = unalignedPool.subarray(1, 4098); // unaligned byteOffset=1, len=4097
    const nonZeroTailPool = new Uint8Array(4099);
    nonZeroTailPool[4098] = 0x5a; // tail byte after 4-byte loop
    const nonZeroTail = nonZeroTailPool.subarray(1, 4099); // unaligned byteOffset=1, len=4098

    uint32AllocCount = 0;
    syncWriteCalls = 0;

    // 1. Aligned all-zero write to known-zero page -> skipped, 0 Uint32Array allocs
    await handleOpfsWorkerMessage({
      id: 2,
      op: "write",
      offset: 0,
      buffer: alignedZero,
    });
    assert.equal(replies.at(-1).ok, true);
    assert.equal(replies.at(-1).bytesWritten, 4096);
    assert.equal(syncWriteCalls, 0);

    // 2. Unaligned all-zero write across known-zero pages -> skipped, 0 Uint32Array allocs
    await handleOpfsWorkerMessage({
      id: 3,
      op: "write",
      offset: 4096,
      buffer: unalignedZero,
    });
    assert.equal(replies.at(-1).ok, true);
    assert.equal(replies.at(-1).bytesWritten, 4097);
    assert.equal(syncWriteCalls, 0);

    // 3. Non-zero tail byte must NOT be treated as all-zero -> written to syncHandle
    await handleOpfsWorkerMessage({
      id: 4,
      op: "write",
      offset: 8192,
      buffer: nonZeroTail,
    });
    assert.equal(replies.at(-1).ok, true);
    assert.equal(replies.at(-1).bytesWritten, 4098);
    assert.equal(syncWriteCalls, 1);
    assert.equal(backing[8192 + 4097], 0x5a);
    assert.equal(uint32AllocCount, 0);
  } finally {
    globalThis.Uint32Array = origUint32Array;
    if (origSelf === undefined) delete globalThis.self;
    else globalThis.self = origSelf;
    if (origNav === undefined) delete globalThis.navigator;
    else Object.defineProperty(globalThis, "navigator", { configurable: true, value: origNav });
  }
});
