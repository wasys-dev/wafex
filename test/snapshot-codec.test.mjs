// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  computeCrc32,
  decodeMemorySnapshot,
  decodeMemorySnapshotCompressed,
  encodeMemorySnapshot,
  encodeMemorySnapshotCompressed,
  isZeroPage,
} from "../runtime/snapshot/snapshot-codec.mjs";

test("isZeroPage detects all-zero vs non-zero aligned/unaligned spans", () => {
  const buf = new Uint8Array(8192);
  assert.equal(isZeroPage(buf, 0, 4096), true);
  assert.equal(isZeroPage(buf, 1, 4095), true);

  buf[4095] = 1;
  assert.equal(isZeroPage(buf, 0, 4096), false);
  assert.equal(isZeroPage(buf, 4096, 4096), true);

  buf[4100] = 0x5a;
  assert.equal(isZeroPage(buf, 4096, 4096), false);
});

test("encodeMemorySnapshot skips all-zero pages and decodeMemorySnapshot round-trips accurately", () => {
  const pageSize = 4096;
  const totalPages = 64;
  const mem = new Uint8Array(totalPages * pageSize + 512); // includes partial tail page

  // Populate only 3 pages: page 0, page 17, and partial tail page 64.
  mem[0] = 0xde;
  mem[4095] = 0xad;
  mem[17 * pageSize + 123] = 0xbe;
  mem[64 * pageSize + 511] = 0xef;

  const meta = {
    fingerprint: "fp-w199-test",
    diskUid: "disk-uid-123",
    diskWriteGeneration: 7,
    createdAt: "2026-12-04T20:45:00.000Z",
  };
  const encoded = encodeMemorySnapshot(mem, meta);

  // Sparse encoding should be much smaller than 256 KiB (only ~3 pages + header/metadata).
  assert.ok(encoded.byteLength < 10_000, `expected sparse snapshot < 10KB, got ${encoded.byteLength}`);
  assert.equal(new TextDecoder().decode(encoded.subarray(0, 8)), "FEXSNAP1");

  const decoded = decodeMemorySnapshot(encoded, {
    expectedFingerprint: "fp-w199-test",
    expectedDiskUid: "disk-uid-123",
    expectedDiskWriteGeneration: 7,
  });
  assert.deepEqual(decoded.pages, [0, 17, 64]);
  assert.equal(decoded.meta.nonZeroPages, 3);
  assert.equal(decoded.meta.memoryBytes, mem.byteLength);
  assert.equal(decoded.meta.pageSize, 4096);
  assert.equal(decoded.meta.createdAt, "2026-12-04T20:45:00.000Z");
  assert.equal(Buffer.compare(Buffer.from(decoded.memory), Buffer.from(mem)), 0);

  // Decoding into a pre-allocated dirty target buffer zeroes untouched pages.
  const dirtyTarget = new Uint8Array(mem.byteLength).fill(0xff);
  const decodedInto = decodeMemorySnapshot(encoded, { target: dirtyTarget });
  assert.equal(decodedInto.memory, dirtyTarget);
  assert.equal(dirtyTarget[pageSize], 0);
  assert.equal(dirtyTarget[17 * pageSize + 123], 0xbe);
});

test("decodeMemorySnapshot rejects bad magic, CRC-32 corruption, metadata mismatches, and truncated/overflowing payloads", () => {
  const mem = new Uint8Array(4096 * 4);
  mem[4096] = 0x42;
  const encoded = encodeMemorySnapshot(mem, {
    fingerprint: "fp-1",
    diskUid: "uid-1",
    diskWriteGeneration: 3,
  });

  // 1. Bad magic
  const badMagic = encoded.slice();
  badMagic[0] = 0x00;
  assert.throws(() => decodeMemorySnapshot(badMagic), /bad magic/);

  // 2. CRC-32 corruption
  const badCrc = encoded.slice();
  badCrc[badCrc.byteLength - 1] ^= 0xff;
  assert.throws(() => decodeMemorySnapshot(badCrc), /CRC-32 mismatch/);

  // 3. Metadata mismatches
  assert.throws(() => decodeMemorySnapshot(encoded, { expectedFingerprint: "fp-2" }), /fingerprint mismatch/);
  assert.throws(() => decodeMemorySnapshot(encoded, { expectedDiskUid: "uid-2" }), /diskUid mismatch/);
  assert.throws(
    () => decodeMemorySnapshot(encoded, { expectedDiskWriteGeneration: 4 }),
    /diskWriteGeneration mismatch/,
  );

  // 4. Truncated payload with valid CRC-32
  const truncated = encoded.slice(0, encoded.byteLength - 10);
  const newCrc = computeCrc32(truncated, 24, truncated.byteLength);
  new DataView(truncated.buffer).setUint32(20, newCrc, true);
  assert.throws(() => decodeMemorySnapshot(truncated), /payload size mismatch/);
});

test("encodeMemorySnapshot and decodeMemorySnapshot round-trip 16 MiB SharedArrayBuffer with tight sparse compression", () => {
  const size = 16 * 1024 * 1024;
  const pageSize = 4096;
  const sab = new SharedArrayBuffer(size);
  const srcView = new Uint8Array(sab);

  // Dirty only 2 pages in the 16 MiB SharedArrayBuffer.
  srcView[12 * pageSize + 7] = 0xab;
  srcView[3000 * pageSize + 4095] = 0xcd;

  const encoded = encodeMemorySnapshot(srcView, {
    fingerprint: "fp-sab-16m",
    diskUid: "uid-sab",
    diskWriteGeneration: 1,
  });
  assert.ok(encoded.byteLength < 100_000, `expected < 100,000 bytes, got ${encoded.byteLength}`);

  // Copy encoded into a SharedArrayBuffer as well to verify Blink-WebIDL-safe decode from SAB.
  const encodedSab = new SharedArrayBuffer(encoded.byteLength);
  const encodedSabView = new Uint8Array(encodedSab);
  encodedSabView.set(encoded);

  const restoreSab = new SharedArrayBuffer(size);
  const restoreView = new Uint8Array(restoreSab);
  restoreView.fill(0x55);

  const decoded = decodeMemorySnapshot(encodedSabView, {
    expectedFingerprint: "fp-sab-16m",
    expectedDiskUid: "uid-sab",
    expectedDiskWriteGeneration: 1,
    target: restoreView,
  });
  assert.deepEqual(decoded.pages, [12, 3000]);
  assert.equal(decoded.meta.nonZeroPages, 2);
  assert.equal(restoreView[0], 0);
  assert.equal(restoreView[12 * pageSize + 7], 0xab);
  assert.equal(restoreView[3000 * pageSize + 4095], 0xcd);
  assert.equal(restoreView[size - 1], 0);
});

test("encodeMemorySnapshotCompressed and decodeMemorySnapshotCompressed compress with flags&1 and support fallback", async () => {
  const pageSize = 4096;
  const mem = new Uint8Array(pageSize * 8);
  // Fill 4 pages with repetitive non-zero patterns that compress well under deflate.
  mem.fill(0x5a, 0, pageSize * 2);
  mem.fill(0xa5, pageSize * 4, pageSize * 6);

  const uncompressed = encodeMemorySnapshot(mem, { fingerprint: "fp-comp", diskUid: "uid-c", diskWriteGeneration: 9 });
  const compressed = await encodeMemorySnapshotCompressed(mem, {
    fingerprint: "fp-comp",
    diskUid: "uid-c",
    diskWriteGeneration: 9,
    compress: true,
  });

  const dv = new DataView(compressed.buffer, compressed.byteOffset, compressed.byteLength);
  assert.equal(dv.getUint32(12, true) & 0x01, 0x01);
  assert.ok(compressed.byteLength < uncompressed.byteLength / 2, `expected >2x compression: ${compressed.byteLength} vs ${uncompressed.byteLength}`);

  // Synchronous decodeMemorySnapshot rejects compressed snapshots cleanly.
  assert.throws(() => decodeMemorySnapshot(compressed), /unsupported flags/);

  // Async decodeMemorySnapshotCompressed restores both compressed and uncompressed snapshots.
  const decodedComp = await decodeMemorySnapshotCompressed(compressed, {
    expectedFingerprint: "fp-comp",
    expectedDiskUid: "uid-c",
    expectedDiskWriteGeneration: 9,
  });
  assert.deepEqual(decodedComp.pages, [0, 1, 4, 5]);
  assert.equal(Buffer.compare(Buffer.from(decodedComp.memory), Buffer.from(mem)), 0);

  const decodedUncomp = await decodeMemorySnapshotCompressed(uncompressed);
  assert.equal(Buffer.compare(Buffer.from(decodedUncomp.memory), Buffer.from(mem)), 0);

  // Also verify compress: false produces flags=0 and node:zlib fallback when CompressionStream is absent.
  const noComp = await encodeMemorySnapshotCompressed(mem, { compress: false });
  assert.equal(new DataView(noComp.buffer, noComp.byteOffset, noComp.byteLength).getUint32(12, true), 0);

  const origCS = globalThis.CompressionStream;
  const origDS = globalThis.DecompressionStream;
  globalThis.CompressionStream = undefined;
  globalThis.DecompressionStream = undefined;
  try {
    const zlibCompressed = await encodeMemorySnapshotCompressed(mem, { fingerprint: "fp-zlib" });
    const zlibDecoded = await decodeMemorySnapshotCompressed(zlibCompressed, { expectedFingerprint: "fp-zlib" });
    assert.equal(Buffer.compare(Buffer.from(zlibDecoded.memory), Buffer.from(mem)), 0);
  } finally {
    globalThis.CompressionStream = origCS;
    globalThis.DecompressionStream = origDS;
  }
});

test("encodeMemorySnapshot scans pages with a single hoisted Uint32Array instead of per-page allocations", () => {
  const pageSize = 4096;
  const totalPages = 64;
  const mem = new Uint8Array(pageSize * totalPages);
  mem[5 * pageSize + 17] = 0x42;
  mem[63 * pageSize + 4095] = 0x7f;

  const OrigU32 = globalThis.Uint32Array;
  let u32AllocsForMem = 0;
  globalThis.Uint32Array = class TrackedU32 extends OrigU32 {
    constructor(...args) {
      super(...args);
      if (args[0] === mem.buffer) {
        u32AllocsForMem += 1;
      }
    }
  };

  try {
    const encoded = encodeMemorySnapshot(mem, { pageSize });
    assert.equal(u32AllocsForMem, 1);
    const decoded = decodeMemorySnapshot(encoded);
    assert.deepEqual(decoded.pages, [5, 63]);
    assert.equal(decoded.memory[5 * pageSize + 17], 0x42);
    assert.equal(decoded.memory[63 * pageSize + 4095], 0x7f);
  } finally {
    globalThis.Uint32Array = OrigU32;
  }
});

test("SnapshotCodec handles 0-byte memory, isZeroPage bounds, bad version/flags/JSON, and small target RangeError", async () => {
  const buf = new Uint8Array(16);
  assert.equal(isZeroPage(buf, 0, 0), true);
  assert.throws(() => isZeroPage(buf, -1, 4), RangeError);
  assert.throws(() => isZeroPage(buf, 0, 17), RangeError);

  // 0-byte memory round-trip (uncompressed and compressed)
  const emptyEnc = encodeMemorySnapshot(new Uint8Array(0));
  const emptyDec = decodeMemorySnapshot(emptyEnc);
  assert.equal(emptyDec.memory.byteLength, 0);
  assert.deepEqual(emptyDec.pages, []);

  const emptyComp = await encodeMemorySnapshotCompressed(new Uint8Array(0));
  const emptyCompDec = await decodeMemorySnapshotCompressed(emptyComp);
  assert.equal(emptyCompDec.memory.byteLength, 0);

  // Bad version, unsupported flags, and small target RangeError
  const src = new Uint8Array(4096);
  src[0] = 0x99;
  const encoded = encodeMemorySnapshot(src);

  const badVer = encoded.slice();
  badVer[8] = 2; // version=2
  assert.throws(() => decodeMemorySnapshot(badVer), /unsupported version/);

  const badFlags = encoded.slice();
  badFlags[12] = 0x02; // unsupported flag
  assert.throws(() => decodeMemorySnapshot(badFlags), /unsupported flags/);

  assert.throws(() => decodeMemorySnapshot(encoded, { target: new Uint8Array(1024) }), RangeError);
});

test("SnapshotCodec handles multi-page sparse SharedArrayBuffer with unaligned tail bytes (compressed and uncompressed)", async () => {
  const totalBytes = 64 * 4096 + 137; // 262,281 bytes with partial trailing page
  const sab = new SharedArrayBuffer(totalBytes);
  const view = new Uint8Array(sab);
  // Populate sparse pages: page 0, page 31, and partial tail page 64
  view[0] = 0x12;
  view[4095] = 0x34;
  view[31 * 4096 + 100] = 0x56;
  view[64 * 4096 + 136] = 0x78;

  const compressed = await encodeMemorySnapshotCompressed(view, {
    fingerprint: "fp-large",
    diskUid: "uid-large",
    diskWriteGeneration: 7,
  });
  const encodedSab = new SharedArrayBuffer(compressed.byteLength);
  new Uint8Array(encodedSab).set(compressed);

  const targetSab = new SharedArrayBuffer(totalBytes);
  const targetView = new Uint8Array(targetSab);
  targetView.fill(0xaa); // verify decode zeros non-present pages

  const decoded = await decodeMemorySnapshotCompressed(encodedSab, {
    target: targetView,
    expectedFingerprint: "fp-large",
    expectedDiskUid: "uid-large",
    expectedDiskWriteGeneration: 7,
  });
  assert.equal(decoded.memory, targetView);
  assert.deepEqual(decoded.pages, [0, 31, 64]);
  assert.equal(targetView[0], 0x12);
  assert.equal(targetView[4095], 0x34);
  assert.equal(targetView[4096], 0);
  assert.equal(targetView[31 * 4096 + 100], 0x56);
  assert.equal(targetView[64 * 4096 + 136], 0x78);
});

test("SnapshotCodec rejects corrupt compressed deflate payload cleanly without unhandled rejection", async () => {
  const mem = new Uint8Array(4096);
  mem[0] = 0x42;
  const encoded = await encodeMemorySnapshotCompressed(mem, { fingerprint: "fp-corrupt" });
  // Corrupt the deflate stream payload and recompute CRC-32 so it reaches inflatePayload().
  const tampered = new Uint8Array(encoded);
  tampered[tampered.byteLength - 1] ^= 0xff;
  tampered[tampered.byteLength - 2] ^= 0xff;
  const crc = computeCrc32(tampered, 24, tampered.byteLength);
  tampered[20] = crc & 0xff;
  tampered[21] = (crc >>> 8) & 0xff;
  tampered[22] = (crc >>> 16) & 0xff;
  tampered[23] = (crc >>> 24) & 0xff;

  await assert.rejects(() => decodeMemorySnapshotCompressed(tampered));
});

test("decodeMemorySnapshot preserves payload when opts.target aliases encoded buffer", () => {
  const mem = new Uint8Array(8192);
  mem[0] = 0xaa;
  mem[4096] = 0xbb;
  mem[8191] = 0xcc;
  const encoded = encodeMemorySnapshot(mem);

  // Exact start overlap: target starts at byte 0 of the same backing buffer.
  const backing = new Uint8Array(Math.max(8192, encoded.byteLength));
  backing.set(encoded, 0);
  const aliasView = backing.subarray(0, encoded.byteLength);
  const decoded = decodeMemorySnapshot(aliasView, { target: backing });
  assert.equal(decoded.memory[0], 0xaa);
  assert.equal(decoded.memory[4096], 0xbb);
  assert.equal(decoded.memory[8191], 0xcc);

  // Shifted partial overlap: target overlaps only the tail of the payload.
  const shifted = new Uint8Array(encoded.byteLength + 8192);
  shifted.set(encoded, 0);
  const targetTail = shifted.subarray(4096, 4096 + 8192);
  const encodedTail = shifted.subarray(0, encoded.byteLength);
  const decodedTail = decodeMemorySnapshot(encodedTail, { target: targetTail });
  assert.equal(decodedTail.memory[0], 0xaa);
  assert.equal(decodedTail.memory[4096], 0xbb);
  assert.equal(decodedTail.memory[8191], 0xcc);
});

test('decodeMemorySnapshot preserves payload when opts.target aliases Node Buffer backing', () => {
  const src = new Uint8Array(64 * 1024);
  for (let i = 0; i < 4096; i++) {
    src[i] = (i * 37 + 11) & 0xff;
    src[4096 * 7 + i] = (i * 19 + 5) & 0xff;
  }
  const encoded = encodeMemorySnapshot(src, { pageSize: 4096 });

  // Case A: Node Buffer starting at byteOffset 0 of target ArrayBuffer.
  const exactBuf = Buffer.alloc(src.byteLength);
  exactBuf.set(encoded, 0);
  const exactSlice = exactBuf.subarray(0, encoded.byteLength);
  const exactTarget = new Uint8Array(exactBuf.buffer, exactBuf.byteOffset, src.byteLength);
  const exactDecoded = decodeMemorySnapshot(exactSlice, { target: exactTarget });
  assert.strictEqual(exactDecoded.memory, exactTarget);
  assert.deepStrictEqual(exactDecoded.memory, src);

  // Case B: Node Buffer shifted inside target ArrayBuffer.
  const shiftedBuf = Buffer.alloc(src.byteLength);
  const shift = 4096;
  shiftedBuf.set(encoded, shift);
  const shiftedSlice = shiftedBuf.subarray(shift, shift + encoded.byteLength);
  const shiftedTarget = new Uint8Array(shiftedBuf.buffer, shiftedBuf.byteOffset, src.byteLength);
  const shiftedDecoded = decodeMemorySnapshot(shiftedSlice, { target: shiftedTarget });
  assert.strictEqual(shiftedDecoded.memory, shiftedTarget);
  assert.deepStrictEqual(shiftedDecoded.memory, src);
});
