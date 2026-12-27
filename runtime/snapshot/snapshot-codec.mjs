// SPDX-License-Identifier: MIT
// Adapted in part from MIT pithings/unkernel (js/core/snapshot.ts, js/core/kwsparse.ts);
// see THIRD_PARTY_NOTICES.md.

const MAGIC = [0x46, 0x45, 0x58, 0x53, 0x4e, 0x41, 0x50, 0x31]; // "FEXSNAP1"
const FORMAT_VERSION = 1;
const FLAG_DEFLATE = 0x01;
const HEADER_BYTES = 24;
const DEFAULT_PAGE_SIZE = 4096;

const CRC32_TABLE = (() => {
  const table = new Uint32Array(256);
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let k = 0; k < 8; k++) {
      c = (c & 1) !== 0 ? (0xedb88320 ^ (c >>> 1)) : (c >>> 1);
    }
    table[i] = c >>> 0;
  }
  return table;
})();

const textEncoder = new TextEncoder();
const textDecoder = new TextDecoder("utf-8", { fatal: true });

export function computeCrc32(bytes, start = 0, end = bytes.byteLength) {
  let crc = 0xffffffff;
  for (let i = start; i < end; i++) {
    crc = CRC32_TABLE[(crc ^ bytes[i]) & 0xff] ^ (crc >>> 8);
  }
  return (crc ^ 0xffffffff) >>> 0;
}

function toUint8Array(input, label) {
  if (input instanceof Uint8Array) return input;
  if (ArrayBuffer.isView(input)) {
    return new Uint8Array(input.buffer, input.byteOffset, input.byteLength);
  }
  if (input instanceof ArrayBuffer || (typeof SharedArrayBuffer === "function" && input instanceof SharedArrayBuffer)) {
    return new Uint8Array(input);
  }
  throw new TypeError(`${label} must be a Uint8Array, ArrayBuffer, or TypedArray`);
}

function writeU32LE(buf, off, value) {
  buf[off] = value & 0xff;
  buf[off + 1] = (value >>> 8) & 0xff;
  buf[off + 2] = (value >>> 16) & 0xff;
  buf[off + 3] = (value >>> 24) & 0xff;
}

function readU32LE(buf, off) {
  return (
    (buf[off] |
      (buf[off + 1] << 8) |
      (buf[off + 2] << 16) |
      (buf[off + 3] << 24)) >>>
    0
  );
}

/**
 * Return true iff all bytes in `bytes[offset .. offset + len)` are zero.
 * Uses 32-bit word scanning when 4-byte aligned, with scalar tail handling.
 */
export function isZeroPage(bytes, offset = 0, len = bytes.byteLength - offset) {
  if (offset < 0 || len < 0 || offset + len > bytes.byteLength) {
    throw new RangeError("isZeroPage range out of bounds");
  }
  if (len === 0) return true;
  let i = offset;
  const end = offset + len;
  const absOff = bytes.byteOffset + offset;
  if ((absOff & 3) === 0 && len >= 4) {
    const wordCount = len >>> 2;
    const words = new Uint32Array(bytes.buffer, absOff, wordCount);
    for (let w = 0; w < wordCount; w++) {
      if (words[w] !== 0) return false;
    }
    i = offset + (wordCount << 2);
  }
  for (; i < end; i++) {
    if (bytes[i] !== 0) return false;
  }
  return true;
}

function isZeroPageWithWords(src, words, pageStart, pageLen) {
  let i = pageStart;
  const end = pageStart + pageLen;
  if (words !== null && (pageStart & 3) === 0 && pageLen >= 4) {
    const wordStart = pageStart >>> 2;
    const wordCount = pageLen >>> 2;
    const wordEnd = wordStart + wordCount;
    for (let w = wordStart; w < wordEnd; w++) {
      if (words[w] !== 0) return false;
    }
    i = pageStart + (wordCount << 2);
  }
  for (; i < end; i++) {
    if (src[i] !== 0) return false;
  }
  return true;
}

function prepareEncodePlan(memoryBytes, meta = {}) {
  const src = toUint8Array(memoryBytes, "memoryBytes");
  const totalBytes = src.byteLength;
  const pageSize = meta?.pageSize ?? DEFAULT_PAGE_SIZE;
  if (!Number.isSafeInteger(pageSize) || pageSize <= 0) {
    throw new RangeError("Snapshot pageSize must be a positive safe integer");
  }

  const words =
    (src.byteOffset & 3) === 0 && totalBytes >= 4
      ? new Uint32Array(src.buffer, src.byteOffset, totalBytes >>> 2)
      : null;
  const totalPages = Math.ceil(totalBytes / pageSize);
  const nonZeroIndices = [];
  let payloadBytes = 0;
  for (let p = 0; p < totalPages; p++) {
    const pageStart = p * pageSize;
    const pageLen = Math.min(pageSize, totalBytes - pageStart);
    if (!isZeroPageWithWords(src, words, pageStart, pageLen)) {
      nonZeroIndices.push(p);
      payloadBytes += pageLen;
    }
  }

  const metaObj = {
    fingerprint: meta?.fingerprint ?? null,
    diskUid: meta?.diskUid ?? null,
    diskWriteGeneration: meta?.diskWriteGeneration ?? 0,
    memoryBytes: totalBytes,
    pageSize,
    nonZeroPages: nonZeroIndices.length,
    createdAt: meta?.createdAt ?? new Date().toISOString(),
  };
  const metaBytes = textEncoder.encode(JSON.stringify(metaObj));
  const bodyBytesLen = nonZeroIndices.length * 4 + payloadBytes;
  return { src, totalBytes, pageSize, nonZeroIndices, metaBytes, bodyBytesLen };
}

function writeHeaderAndMeta(out, flags, metaBytes) {
  for (let i = 0; i < MAGIC.length; i++) {
    out[i] = MAGIC[i];
  }
  writeU32LE(out, 8, FORMAT_VERSION);
  writeU32LE(out, 12, flags);
  writeU32LE(out, 16, metaBytes.byteLength);
  out.set(metaBytes, HEADER_BYTES);
  return HEADER_BYTES + metaBytes.byteLength;
}

function writeBody(src, totalBytes, pageSize, nonZeroIndices, out, startCursor) {
  let cursor = startCursor;
  for (let i = 0; i < nonZeroIndices.length; i++) {
    writeU32LE(out, cursor, nonZeroIndices[i]);
    cursor += 4;
  }
  for (let i = 0; i < nonZeroIndices.length; i++) {
    const pageStart = nonZeroIndices[i] * pageSize;
    const pageLen = Math.min(pageSize, totalBytes - pageStart);
    out.set(src.subarray(pageStart, pageStart + pageLen), cursor);
    cursor += pageLen;
  }
  return cursor;
}

/**
 * Encode a sparse memory snapshot in `FEXSNAP1` format, omitting all-zero pages.
 */
export function encodeMemorySnapshot(memoryBytes, meta = {}) {
  const { src, totalBytes, pageSize, nonZeroIndices, metaBytes, bodyBytesLen } = prepareEncodePlan(memoryBytes, meta);
  const out = new Uint8Array(HEADER_BYTES + metaBytes.byteLength + bodyBytesLen);
  const bodyStart = writeHeaderAndMeta(out, 0, metaBytes);
  writeBody(src, totalBytes, pageSize, nonZeroIndices, out, bodyStart);
  const crc = computeCrc32(out, HEADER_BYTES, out.byteLength);
  writeU32LE(out, 20, crc);
  return out;
}

async function runTransformStream(StreamCtor, bytes) {
  const input =
    typeof SharedArrayBuffer === "function" && bytes.buffer instanceof SharedArrayBuffer
      ? new Uint8Array(bytes)
      : bytes;
  const stream = new StreamCtor("deflate");
  const writer = stream.writable.getWriter();
  const reader = stream.readable.getReader();
  const writePromise = writer.write(input).then(() => writer.close());
  // Prevent unhandledRejection if reader.read() fails first on corrupt deflate input.
  writePromise.catch(() => {});
  const chunks = [];
  let total = 0;
  while (true) {
    const { value, done } = await reader.read();
    if (done) break;
    if (value && value.byteLength > 0) {
      chunks.push(value);
      total += value.byteLength;
    }
  }
  await writePromise;
  if (chunks.length === 1) {
    return chunks[0];
  }
  const out = new Uint8Array(total);
  let off = 0;
  for (let i = 0; i < chunks.length; i++) {
    out.set(chunks[i], off);
    off += chunks[i].byteLength;
  }
  return out;
}

async function deflatePayload(bytes) {
  if (typeof CompressionStream === "function") {
    return runTransformStream(CompressionStream, bytes);
  }
  const zlib = await import("node:zlib");
  const input =
    typeof SharedArrayBuffer === "function" && bytes.buffer instanceof SharedArrayBuffer
      ? new Uint8Array(bytes)
      : bytes;
  return new Uint8Array(zlib.deflateSync(input));
}

async function inflatePayload(bytes) {
  if (typeof DecompressionStream === "function") {
    return runTransformStream(DecompressionStream, bytes);
  }
  const zlib = await import("node:zlib");
  const input =
    typeof SharedArrayBuffer === "function" && bytes.buffer instanceof SharedArrayBuffer
      ? new Uint8Array(bytes)
      : bytes;
  return new Uint8Array(zlib.inflateSync(input));
}

/**
 * Async variant of `encodeMemorySnapshot` supporting `compress` (deflate via
 * `CompressionStream` with `node:zlib` fallback, `flags & 0x01`).
 */
export async function encodeMemorySnapshotCompressed(memoryBytes, meta = {}) {
  const shouldCompress = meta?.compress !== false;
  if (!shouldCompress) {
    return encodeMemorySnapshot(memoryBytes, meta);
  }
  const { src, totalBytes, pageSize, nonZeroIndices, metaBytes, bodyBytesLen } = prepareEncodePlan(memoryBytes, meta);
  const rawBody = new Uint8Array(bodyBytesLen);
  writeBody(src, totalBytes, pageSize, nonZeroIndices, rawBody, 0);
  const compressedBody = await deflatePayload(rawBody);

  const out = new Uint8Array(HEADER_BYTES + metaBytes.byteLength + compressedBody.byteLength);
  const bodyStart = writeHeaderAndMeta(out, FLAG_DEFLATE, metaBytes);
  out.set(compressedBody, bodyStart);
  const crc = computeCrc32(out, HEADER_BYTES, out.byteLength);
  writeU32LE(out, 20, crc);
  return out;
}

function decodeHeaderAndMeta(src, opts, allowedFlagsMask) {
  if (src.byteLength < HEADER_BYTES) {
    throw new Error("Invalid snapshot: truncated header");
  }
  for (let i = 0; i < MAGIC.length; i++) {
    if (src[i] !== MAGIC[i]) {
      throw new Error("Invalid snapshot: bad magic");
    }
  }
  const version = readU32LE(src, 8);
  if (version !== FORMAT_VERSION) {
    throw new Error(`Invalid snapshot: unsupported version ${version}`);
  }
  const flags = readU32LE(src, 12);
  if ((flags & ~allowedFlagsMask) !== 0) {
    throw new Error(`Invalid snapshot: unsupported flags ${flags}`);
  }
  const metaLen = readU32LE(src, 16);
  const expectedCrc = readU32LE(src, 20);
  if (metaLen > src.byteLength - HEADER_BYTES) {
    throw new Error("Invalid snapshot: metadata exceeds buffer length");
  }
  const actualCrc = computeCrc32(src, HEADER_BYTES, src.byteLength);
  if (actualCrc !== expectedCrc) {
    throw new Error(`Invalid snapshot: CRC-32 mismatch (expected 0x${expectedCrc.toString(16)}, got 0x${actualCrc.toString(16)})`);
  }

  const metaSlice =
    typeof SharedArrayBuffer === "function" && src.buffer instanceof SharedArrayBuffer
      ? src.slice(HEADER_BYTES, HEADER_BYTES + metaLen)
      : src.subarray(HEADER_BYTES, HEADER_BYTES + metaLen);
  let meta;
  try {
    meta = JSON.parse(textDecoder.decode(metaSlice));
  } catch (err) {
    throw new Error(`Invalid snapshot: corrupt metadata JSON (${err?.message ?? err})`);
  }
  if (!meta || typeof meta !== "object") {
    throw new Error("Invalid snapshot: metadata must be an object");
  }
  if (!Number.isSafeInteger(meta.memoryBytes) || meta.memoryBytes < 0) {
    throw new Error("Invalid snapshot: invalid memoryBytes");
  }
  if (!Number.isSafeInteger(meta.pageSize) || meta.pageSize <= 0) {
    throw new Error("Invalid snapshot: invalid pageSize");
  }
  if (!Number.isSafeInteger(meta.nonZeroPages) || meta.nonZeroPages < 0) {
    throw new Error("Invalid snapshot: invalid nonZeroPages");
  }

  if (opts?.expectedFingerprint !== undefined && opts.expectedFingerprint !== null && meta.fingerprint !== opts.expectedFingerprint) {
    throw new Error(`Snapshot fingerprint mismatch: expected ${opts.expectedFingerprint}, got ${meta.fingerprint}`);
  }
  if (opts?.expectedDiskUid !== undefined && opts.expectedDiskUid !== null && meta.diskUid !== opts.expectedDiskUid) {
    throw new Error(`Snapshot diskUid mismatch: expected ${opts.expectedDiskUid}, got ${meta.diskUid}`);
  }
  if (
    opts?.expectedDiskWriteGeneration !== undefined &&
    opts.expectedDiskWriteGeneration !== null &&
    meta.diskWriteGeneration !== opts.expectedDiskWriteGeneration
  ) {
    throw new Error(
      `Snapshot diskWriteGeneration mismatch: expected ${opts.expectedDiskWriteGeneration}, got ${meta.diskWriteGeneration}`,
    );
  }
  return { flags, meta, bodyOffset: HEADER_BYTES + metaLen };
}

function decodeBody(bodySrc, bodyOffset, bodyEnd, meta, opts) {
  const indexBytes = meta.nonZeroPages * 4;
  if (!Number.isSafeInteger(indexBytes) || indexBytes > bodyEnd - bodyOffset) {
    throw new Error("Invalid snapshot: page index table exceeds buffer length");
  }

  const totalPages = Math.ceil(meta.memoryBytes / meta.pageSize);
  const pages = new Array(meta.nonZeroPages);
  let prevPage = -1;
  let expectedPayloadBytes = 0;
  for (let i = 0; i < meta.nonZeroPages; i++) {
    const pageIndex = readU32LE(bodySrc, bodyOffset + i * 4);
    if (pageIndex <= prevPage || pageIndex >= totalPages) {
      throw new Error(`Invalid snapshot: out-of-range or unsorted page index ${pageIndex}`);
    }
    prevPage = pageIndex;
    pages[i] = pageIndex;
    expectedPayloadBytes += Math.min(meta.pageSize, meta.memoryBytes - pageIndex * meta.pageSize);
  }

  const payloadOffset = bodyOffset + indexBytes;
  if (payloadOffset + expectedPayloadBytes !== bodyEnd) {
    throw new Error(
      `Invalid snapshot: payload size mismatch (expected ${expectedPayloadBytes}, got ${bodyEnd - payloadOffset})`,
    );
  }

  let payloadSrc = bodySrc;
  let cursor = payloadOffset;
  let memory;
  if (opts?.target !== undefined && opts.target !== null) {
    memory = toUint8Array(opts.target, "target");
    if (memory.byteLength < meta.memoryBytes) {
      throw new RangeError(`Snapshot target buffer (${memory.byteLength}) smaller than memoryBytes (${meta.memoryBytes})`);
    }
    const targetStart = memory.byteOffset;
    const targetEnd = targetStart + meta.memoryBytes;
    const payloadStart = bodySrc.byteOffset + payloadOffset;
    const payloadEnd = bodySrc.byteOffset + bodyEnd;
    if (memory.buffer === bodySrc.buffer && targetStart < payloadEnd && payloadStart < targetEnd) {
      payloadSrc = new Uint8Array(bodySrc.subarray(payloadOffset, bodyEnd));
      cursor = 0;
    }
    memory.fill(0, 0, meta.memoryBytes);
  } else {
    memory = new Uint8Array(meta.memoryBytes);
  }

  for (let i = 0; i < pages.length; i++) {
    const pageStart = pages[i] * meta.pageSize;
    const pageLen = Math.min(meta.pageSize, meta.memoryBytes - pageStart);
    memory.set(payloadSrc.subarray(cursor, cursor + pageLen), pageStart);
    cursor += pageLen;
  }

  return { meta, memory, pages };
}

/**
 * Decode and validate an uncompressed `FEXSNAP1` sparse memory snapshot.
 */
export function decodeMemorySnapshot(encoded, opts = {}) {
  const src = toUint8Array(encoded, "encoded");
  const { meta, bodyOffset } = decodeHeaderAndMeta(src, opts, 0);
  return decodeBody(src, bodyOffset, src.byteLength, meta, opts);
}

/**
 * Async variant of `decodeMemorySnapshot` supporting both uncompressed (`flags === 0`)
 * and deflate-compressed (`flags & 0x01`) `FEXSNAP1` snapshots.
 */
export async function decodeMemorySnapshotCompressed(encoded, opts = {}) {
  const src = toUint8Array(encoded, "encoded");
  const { flags, meta, bodyOffset } = decodeHeaderAndMeta(src, opts, FLAG_DEFLATE);
  if ((flags & FLAG_DEFLATE) === 0) {
    return decodeBody(src, bodyOffset, src.byteLength, meta, opts);
  }
  const inflated = await inflatePayload(src.subarray(bodyOffset));
  return decodeBody(inflated, 0, inflated.byteLength, meta, opts);
}
