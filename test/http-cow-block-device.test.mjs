// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

import {
  createHttpCowBlockDevice,
  MAX_HTTP_COW_DISK_BYTES,
} from "@wasys-dev/web-devices/display/HttpCowBlockDevice.js";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(__dirname, "..");

test("HttpCowBlockDevice validates options and supports up to 8 GiB capacity without eager allocation", async () => {
  assert.equal(MAX_HTTP_COW_DISK_BYTES, 8 * 1024 * 1024 * 1024);

  assert.throws(() => createHttpCowBlockDevice({ capacity: 0, fetchChunk: async () => new Uint8Array(0) }), RangeError);
  assert.throws(() => createHttpCowBlockDevice({ capacity: 513, fetchChunk: async () => new Uint8Array(0) }), RangeError);
  assert.throws(
    () => createHttpCowBlockDevice({ capacity: MAX_HTTP_COW_DISK_BYTES + 512, fetchChunk: async () => new Uint8Array(0) }),
    RangeError,
  );
  assert.throws(() => createHttpCowBlockDevice({ capacity: 65536, fetchChunk: null }), TypeError);
  assert.throws(
    () => createHttpCowBlockDevice({ capacity: 65536, maxCleanBytes: 1024, fetchChunk: async () => new Uint8Array(0) }),
    RangeError,
  );

  // 8 GiB sparse device instantiates cleanly and serves reads on-demand
  const tailOffset = MAX_HTTP_COW_DISK_BYTES - 65536;
  const fetches = [];
  const dev = createHttpCowBlockDevice({
    capacity: MAX_HTTP_COW_DISK_BYTES,
    fetchChunk: async (offset, length) => {
      fetches.push([offset, length]);
      const buf = new Uint8Array(length);
      buf[0] = 0x5a;
      buf[length - 1] = 0xa5;
      return buf;
    },
  });
  assert.equal(dev.capacity, MAX_HTTP_COW_DISK_BYTES);
  const out = new Uint8Array(512);
  assert.equal(await dev.read(MAX_HTTP_COW_DISK_BYTES - 512, out), 512);
  assert.equal(out[511], 0xa5);
  assert.deepEqual(fetches, [[tailOffset, 65536]]);
  await dev.close();
});

test("HttpCowBlockDevice caches clean pages with LRU eviction and coalesces concurrent fetches", async () => {
  const pageSize = 4096;
  const capacity = pageSize * 4;
  const backing = new Uint8Array(capacity);
  for (let p = 0; p < 4; p++) {
    backing.fill(0x10 + p, p * pageSize, (p + 1) * pageSize);
  }

  let fetchCalls = 0;
  let releaseFetch;
  const gate = new Promise((resolve) => {
    releaseFetch = resolve;
  });

  const dev = createHttpCowBlockDevice({
    capacity,
    pageSize,
    maxCleanBytes: pageSize * 2,
    fetchChunk: async (offset, length) => {
      fetchCalls += 1;
      if (offset === 0) {
        await gate;
      }
      return backing.slice(offset, offset + length);
    },
  });

  // Two concurrent reads to page 0 coalesce into 1 fetchChunk call
  const r1 = new Uint8Array(512);
  const r2 = new Uint8Array(512);
  const p1 = dev.read(0, r1);
  const p2 = dev.read(512, r2);
  releaseFetch();
  await Promise.all([p1, p2]);
  assert.equal(fetchCalls, 1);
  assert.equal(r1[0], 0x10);
  assert.equal(r2[0], 0x10);
  assert.equal(dev.getStats().coalescedFetches, 1);

  // Read page 1 -> cache now holds [0, 1]
  const tmp = new Uint8Array(512);
  await dev.read(pageSize, tmp);
  assert.equal(tmp[0], 0x11);
  assert.equal(fetchCalls, 2);

  // Re-read page 0 -> cache hit, promotes page 0 to MRU ([1, 0])
  await dev.read(0, tmp);
  assert.equal(fetchCalls, 2);
  assert.equal(dev.getStats().cacheHits, 1);

  // Read page 2 -> evicts page 1 (LRU), cache holds [0, 2]
  await dev.read(pageSize * 2, tmp);
  assert.equal(tmp[0], 0x12);
  assert.equal(fetchCalls, 3);
  assert.equal(dev.getStats().evictions, 1);

  // Reading page 0 is still a cache hit; reading page 1 misses and refetches
  await dev.read(0, tmp);
  assert.equal(fetchCalls, 3);
  await dev.read(pageSize, tmp);
  assert.equal(fetchCalls, 4);
  assert.equal(dev.getStats().evictions, 2);

  await dev.close();
});

test("HttpCowBlockDevice isolates CoW dirty pages, tracks writeZeroes, and enforces close()", async () => {
  const pageSize = 4096;
  const capacity = pageSize * 4;
  const backing = new Uint8Array(capacity).fill(0x77);
  let fetchCalls = 0;

  const dev = createHttpCowBlockDevice({
    capacity,
    pageSize,
    maxCleanBytes: pageSize,
    fetchChunk: async (offset, length) => {
      fetchCalls += 1;
      return backing.slice(offset, offset + length);
    },
  });

  // Partial write to page 0 fetches base page once, then modifies CoW dirty copy
  const patch = new Uint8Array(512).fill(0x33);
  assert.equal(await dev.write(512, patch), 512);
  assert.equal(fetchCalls, 1);
  assert.equal(dev.getStats().dirtyPages, 1);

  // Reading across page 0..1 fetches page 1 and preserves dirty + clean bytes
  const span = new Uint8Array(pageSize);
  await dev.read(512, span);
  assert.equal(span[0], 0x33);
  assert.equal(span[512], 0x77);
  assert.equal(span[pageSize - 1], 0x77);
  assert.equal(dev.getStats().dirtyHits, 1);

  // Thrashing clean cache with page 2 & 3 never evicts dirty page 0
  const tmp = new Uint8Array(512);
  await dev.read(pageSize * 2, tmp);
  await dev.read(pageSize * 3, tmp);
  await dev.read(0, tmp);
  assert.equal(tmp[0], 0x77);
  await dev.read(512, tmp);
  assert.equal(tmp[0], 0x33);

  // Full-page all-zero write and writeZeroes track zeroPages without fetching
  const zeroPage = new Uint8Array(pageSize);
  await dev.write(pageSize * 2, zeroPage);
  await dev.writeZeroes(pageSize * 3, pageSize);
  assert.equal(dev.getStats().skippedZeroWrites, 1);
  assert.equal(dev.getStats().zeroPages, 2);

  const zOut = new Uint8Array(pageSize);
  zOut.fill(0xff);
  await dev.read(pageSize * 3, zOut);
  assert.equal(zOut.every((b) => b === 0), true);
  assert.equal(dev.getStats().zeroPageReadHits, 1);

  // Partial writeZeroes on page 0 clears only the requested sector
  await dev.writeZeroes(512, 512);
  await dev.read(512, tmp);
  assert.equal(tmp.every((b) => b === 0), true);

  await dev.flush();
  assert.equal(dev.getStats().flushes, 1);

  await dev.close();
  await dev.close(); // idempotent
  assert.equal(dev.getStats().closed, true);
  await assert.rejects(() => dev.read(0, tmp), /closed/);
  await assert.rejects(() => dev.write(0, tmp), /closed/);
  await assert.rejects(() => dev.writeZeroes(0, 512), /closed/);
  await assert.rejects(() => dev.flush(), /closed/);
});

test("fex-browser-runner.html wires diskMode === http-cow with HttpCowBlockDevice", () => {
  const runnerPath = path.join(REPO_ROOT, "test", "fex-browser-runner.html");
  const html = fs.readFileSync(runnerPath, "utf8");
  assert.match(html, /diskMode !== "http-cow"/);
  assert.match(html, /diskMode === "http-cow"/);
  assert.match(html, /\/kernel\/dist\/private-display\/HttpCowBlockDevice\.js/);
  assert.match(html, /createHttpCowBlockDevice/);
});

test("HttpCowBlockDevice coalesces sequential read-ahead while preserving CoW dirty precedence", async () => {
  const pageSize = 4096;
  const numPages = 8;
  const capacity = pageSize * numPages;
  const backing = new Uint8Array(capacity);
  for (let p = 0; p < numPages; p++) {
    backing.fill(0x20 + p, p * pageSize, (p + 1) * pageSize);
  }
  const fetchRequests = [];
  const dev = createHttpCowBlockDevice({
    capacity,
    pageSize,
    maxCleanBytes: pageSize * 8,
    fetchChunk: async (offset, length) => {
      fetchRequests.push([offset, length]);
      return backing.slice(offset, offset + length);
    },
  });

  // Dirty page 4 ahead of time to verify read-ahead stops before dirty pages and preserves CoW data
  await dev.write(4 * pageSize, new Uint8Array(pageSize).fill(0x99));
  fetchRequests.length = 0;

  const buf = new Uint8Array(512);
  // Page 0: single-page fetch (seqMissStreak = 1)
  await dev.read(0 * pageSize, buf);
  assert.equal(buf[0], 0x20);
  // Page 1: triggers read-ahead of pages 1..3 (stops before dirty page 4!)
  await dev.read(1 * pageSize, buf);
  assert.equal(buf[0], 0x21);
  await dev.read(2 * pageSize, buf);
  assert.equal(buf[0], 0x22);
  await dev.read(3 * pageSize, buf);
  assert.equal(buf[0], 0x23);
  await dev.read(4 * pageSize, buf);
  assert.equal(buf[0], 0x99);
  assert.deepEqual(fetchRequests, [
    [0, pageSize],
    [pageSize, 3 * pageSize],
  ]);

  // Continue sequential streaming at pages 5, 6, 7
  await dev.read(5 * pageSize, buf);
  assert.equal(buf[0], 0x25);
  await dev.read(6 * pageSize, buf);
  assert.equal(buf[0], 0x26);
  await dev.read(7 * pageSize, buf);
  assert.equal(buf[0], 0x27);
  // Page 6 coalesced 6..7 in a single 2-page fetch
  assert.equal(fetchRequests.length, 4);
  assert.deepEqual(fetchRequests[3], [6 * pageSize, 2 * pageSize]);
  await dev.close();
});
