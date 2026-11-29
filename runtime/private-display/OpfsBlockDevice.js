// SPDX-License-Identifier: MIT

const MAX_OPFS_DISK_BYTES = 2 * 1024 * 1024 * 1024;
const SEED_CHUNK_BYTES = 4 * 1024 * 1024;

function toUint8Array(value) {
  if (value === null || value === undefined) return null;
  if (value instanceof Uint8Array) return value;
  if (ArrayBuffer.isView(value)) {
    return new Uint8Array(value.buffer, value.byteOffset, value.byteLength);
  }
  if (value instanceof ArrayBuffer) {
    return new Uint8Array(value);
  }
  throw new TypeError("OpfsBlockDevice buffer must be a Uint8Array or ArrayBuffer");
}

function validateSpan(offset, length, capacity, sectorSize, opName) {
  if (!Number.isSafeInteger(offset) || offset < 0) {
    throw new RangeError(`${opName} offset must be a non-negative safe integer`);
  }
  if (!Number.isSafeInteger(length) || length < 0) {
    throw new RangeError(`${opName} length must be a non-negative safe integer`);
  }
  if (offset % sectorSize !== 0 || length % sectorSize !== 0) {
    throw new RangeError(`${opName} range must be aligned to ${sectorSize}-byte sectors`);
  }
  if (length > capacity - offset) {
    throw new RangeError(`${opName} range [${offset}, ${offset + length}) exceeds capacity ${capacity}`);
  }
}

export async function createOpfsBlockDevice(options = {}) {
  const {
    name = "fex-disk.img",
    capacity: requestedCapacity,
    initialImage = null,
    seedChunkReader = null,
    storageRoot = null,
    sectorSize = 512,
    pageSize = 65536,
    maxCachedBytes = 32 * 1024 * 1024,
    reset = false,
  } = options;

  if (typeof name !== "string" || name.length === 0) {
    throw new TypeError("OpfsBlockDevice name must be a non-empty string");
  }
  if (!Number.isSafeInteger(sectorSize) || sectorSize <= 0) {
    throw new RangeError("OpfsBlockDevice sectorSize must be a positive integer");
  }
  if (!Number.isSafeInteger(pageSize) || pageSize <= 0 || pageSize % sectorSize !== 0) {
    throw new RangeError(`OpfsBlockDevice pageSize must be a positive multiple of ${sectorSize}`);
  }
  if (!Number.isSafeInteger(maxCachedBytes) || maxCachedBytes < pageSize) {
    throw new RangeError("OpfsBlockDevice maxCachedBytes must be at least one pageSize");
  }
  if (seedChunkReader !== null && typeof seedChunkReader !== "function") {
    throw new TypeError("OpfsBlockDevice seedChunkReader must be a function");
  }

  const seedBytes = toUint8Array(initialImage);
  const capacity = requestedCapacity ?? seedBytes?.byteLength;
  if (
    !Number.isSafeInteger(capacity) ||
    capacity <= 0 ||
    capacity > MAX_OPFS_DISK_BYTES ||
    capacity % sectorSize !== 0
  ) {
    throw new RangeError(
      `OpfsBlockDevice capacity must be a positive multiple of ${sectorSize} up to 2 GiB`,
    );
  }
  if (seedBytes !== null) {
    if (seedBytes.byteLength % sectorSize !== 0 || seedBytes.byteLength > capacity) {
      throw new RangeError("OpfsBlockDevice initialImage must be sector-aligned and fit within capacity");
    }
  }

  const root =
    storageRoot ??
    (typeof globalThis.navigator !== "undefined" &&
    typeof globalThis.navigator?.storage?.getDirectory === "function"
      ? await globalThis.navigator.storage.getDirectory()
      : null);
  if (!root || typeof root.getFileHandle !== "function") {
    throw new Error("OPFS storageRoot is unavailable");
  }

  const fileHandle = await root.getFileHandle(name, { create: true });
  let syncHandle = null;
  let backend = "writable-stream";
  let seededFromInitial = false;

  if (typeof fileHandle.createSyncAccessHandle === "function") {
    backend = "sync-access-handle";
    syncHandle = await fileHandle.createSyncAccessHandle();
    const existingSize = syncHandle.getSize();
    if (reset || existingSize !== capacity) {
      syncHandle.truncate(capacity);
      if (seedBytes !== null) {
        syncHandle.write(seedBytes, { at: 0 });
        seededFromInitial = true;
      } else if (seedChunkReader !== null) {
        for (let off = 0; off < capacity; off += SEED_CHUNK_BYTES) {
          const chunkLen = Math.min(SEED_CHUNK_BYTES, capacity - off);
          const chunk = toUint8Array(await seedChunkReader(off, chunkLen));
          if (chunk.byteLength !== chunkLen) {
            throw new Error(`seedChunkReader returned ${chunk.byteLength} bytes, expected ${chunkLen}`);
          }
          syncHandle.write(chunk, { at: off });
        }
        seededFromInitial = true;
      }
      syncHandle.flush();
    }
  } else {
    const file = await fileHandle.getFile();
    if (reset || file.size !== capacity) {
      const writable = await fileHandle.createWritable();
      try {
        if (typeof writable.truncate === "function") {
          await writable.truncate(capacity);
        } else if (seedBytes === null && seedChunkReader === null) {
          // Sparse fallback for mock writables without truncate().
          await writable.write({
            type: "write",
            position: capacity - 1,
            data: new Uint8Array(1),
          });
        }
        if (seedBytes !== null) {
          await writable.write({ type: "write", position: 0, data: seedBytes.slice() });
          if (seedBytes.byteLength < capacity && typeof writable.truncate !== "function") {
            await writable.write({
              type: "write",
              position: capacity - 1,
              data: new Uint8Array(1),
            });
          }
          seededFromInitial = true;
        } else if (seedChunkReader !== null) {
          for (let off = 0; off < capacity; off += SEED_CHUNK_BYTES) {
            const chunkLen = Math.min(SEED_CHUNK_BYTES, capacity - off);
            const chunk = toUint8Array(await seedChunkReader(off, chunkLen));
            if (chunk.byteLength !== chunkLen) {
              throw new Error(`seedChunkReader returned ${chunk.byteLength} bytes, expected ${chunkLen}`);
            }
            await writable.write({ type: "write", position: off, data: chunk.slice() });
          }
          seededFromInitial = true;
        }
      } finally {
        await writable.close();
      }
    }
  }

  const maxPages = Math.max(1, Math.floor(maxCachedBytes / pageSize));
  const pageCache = new Map();
  const dirtySectors = new Set();
  let closed = false;
  let evictions = 0;
  let cacheHits = 0;
  let cacheMisses = 0;
  let reads = 0;
  let writes = 0;
  let flushes = 0;
  let bytesRead = 0;
  let bytesWritten = 0;

  function ensureOpen() {
    if (closed) {
      throw new Error("OpfsBlockDevice is closed");
    }
  }

  function pageByteLength(pageIndex) {
    const pageStart = pageIndex * pageSize;
    return Math.min(pageSize, capacity - pageStart);
  }

  function touchPage(pageIndex, entry) {
    pageCache.delete(pageIndex);
    pageCache.set(pageIndex, entry);
  }

  async function writePagesToOpfs(entries) {
    if (entries.length === 0) return;
    const clearPageSectors = (pageIndex, byteLength) => {
      const startSector = (pageIndex * pageSize) / sectorSize;
      const count = Math.ceil(byteLength / sectorSize);
      for (let i = 0; i < count; i++) {
        dirtySectors.delete(startSector + i);
      }
    };
    if (syncHandle) {
      for (const [pageIndex, entry] of entries) {
        syncHandle.write(entry.data, { at: pageIndex * pageSize });
        entry.dirty = false;
        clearPageSectors(pageIndex, entry.data.byteLength);
      }
      syncHandle.flush();
      return;
    }
    const writable = await fileHandle.createWritable({ keepExistingData: true });
    try {
      for (const [pageIndex, entry] of entries) {
        await writable.write({
          type: "write",
          position: pageIndex * pageSize,
          data: entry.data.slice(),
        });
        entry.dirty = false;
        clearPageSectors(pageIndex, entry.data.byteLength);
      }
    } finally {
      await writable.close();
    }
  }

  async function evictIfNeeded() {
    while (pageCache.size >= maxPages) {
      const evictIndex = pageCache.keys().next().value;
      const evictEntry = pageCache.get(evictIndex);
      pageCache.delete(evictIndex);
      evictions += 1;
      if (evictEntry.dirty) {
        await writePagesToOpfs([[evictIndex, evictEntry]]);
      }
    }
  }

  async function loadPage(pageIndex) {
    await evictIfNeeded();
    const pageStart = pageIndex * pageSize;
    const len = pageByteLength(pageIndex);
    const data = new Uint8Array(len);
    if (syncHandle) {
      syncHandle.read(data, { at: pageStart });
    } else {
      const file = await fileHandle.getFile();
      const slice =
        typeof file.slice === "function"
          ? file.slice(pageStart, pageStart + len)
          : { arrayBuffer: () => file.arrayBuffer().then((ab) => ab.slice(pageStart, pageStart + len)) };
      const loaded = new Uint8Array(await slice.arrayBuffer());
      data.set(loaded, 0);
    }
    const entry = { data, dirty: false };
    touchPage(pageIndex, entry);
    return entry;
  }

  function allPagesCached(firstPage, lastPage) {
    for (let p = firstPage; p <= lastPage; p++) {
      if (!pageCache.has(p)) return false;
    }
    return true;
  }

  async function ensurePagesLoaded(firstPage, lastPage) {
    for (let p = firstPage; p <= lastPage; p++) {
      const existing = pageCache.get(p);
      if (existing) {
        cacheHits += 1;
        touchPage(p, existing);
      } else {
        cacheMisses += 1;
        await loadPage(p);
      }
    }
  }

  function applyRead(offset, target, countHits) {
    let cursor = offset;
    let dstOff = 0;
    let remaining = target.byteLength;
    while (remaining > 0) {
      const pageIndex = Math.floor(cursor / pageSize);
      const pageOffset = cursor - pageIndex * pageSize;
      const entry = pageCache.get(pageIndex);
      if (countHits) {
        cacheHits += 1;
        touchPage(pageIndex, entry);
      }
      const chunkLen = Math.min(remaining, entry.data.byteLength - pageOffset);
      target.set(entry.data.subarray(pageOffset, pageOffset + chunkLen), dstOff);
      cursor += chunkLen;
      dstOff += chunkLen;
      remaining -= chunkLen;
    }
    reads += 1;
    bytesRead += target.byteLength;
    return target.byteLength;
  }

  function applyWrite(offset, source, countHits) {
    let cursor = offset;
    let srcOff = 0;
    let remaining = source.byteLength;
    while (remaining > 0) {
      const pageIndex = Math.floor(cursor / pageSize);
      const pageOffset = cursor - pageIndex * pageSize;
      const entry = pageCache.get(pageIndex);
      if (countHits) {
        cacheHits += 1;
        touchPage(pageIndex, entry);
      }
      const chunkLen = Math.min(remaining, entry.data.byteLength - pageOffset);
      entry.data.set(source.subarray(srcOff, srcOff + chunkLen), pageOffset);
      entry.dirty = true;
      cursor += chunkLen;
      srcOff += chunkLen;
      remaining -= chunkLen;
    }
    const startSector = offset / sectorSize;
    const sectorCount = source.byteLength / sectorSize;
    for (let i = 0; i < sectorCount; i++) {
      dirtySectors.add(startSector + i);
    }
    writes += 1;
    bytesWritten += source.byteLength;
    return source.byteLength;
  }

  function applyWriteZeroes(offset, length, countHits) {
    let cursor = offset;
    let remaining = length;
    while (remaining > 0) {
      const pageIndex = Math.floor(cursor / pageSize);
      const pageOffset = cursor - pageIndex * pageSize;
      const entry = pageCache.get(pageIndex);
      if (countHits) {
        cacheHits += 1;
        touchPage(pageIndex, entry);
      }
      const chunkLen = Math.min(remaining, entry.data.byteLength - pageOffset);
      entry.data.fill(0, pageOffset, pageOffset + chunkLen);
      entry.dirty = true;
      cursor += chunkLen;
      remaining -= chunkLen;
    }
    const startSector = offset / sectorSize;
    const sectorCount = length / sectorSize;
    for (let i = 0; i < sectorCount; i++) {
      dirtySectors.add(startSector + i);
    }
    writes += 1;
    bytesWritten += length;
    return length;
  }

  async function flushInternal() {
    const dirtyEntries = [];
    for (const [pageIndex, entry] of pageCache.entries()) {
      if (entry.dirty) {
        dirtyEntries.push([pageIndex, entry]);
      }
    }
    dirtyEntries.sort((a, b) => a[0] - b[0]);
    if (dirtyEntries.length > 0) {
      await writePagesToOpfs(dirtyEntries);
    } else if (syncHandle) {
      syncHandle.flush();
    }
    flushes += 1;
  }

  return {
    capacity,
    read(offset, target) {
      ensureOpen();
      if (!(target instanceof Uint8Array)) {
        throw new TypeError("OpfsBlockDevice read target must be a Uint8Array");
      }
      validateSpan(offset, target.byteLength, capacity, sectorSize, "read");
      if (target.byteLength === 0) {
        reads += 1;
        return 0;
      }
      const firstPage = Math.floor(offset / pageSize);
      const lastPage = Math.floor((offset + target.byteLength - 1) / pageSize);
      if (allPagesCached(firstPage, lastPage)) {
        return applyRead(offset, target, true);
      }
      return ensurePagesLoaded(firstPage, lastPage).then(() => {
        ensureOpen();
        return applyRead(offset, target, false);
      });
    },
    write(offset, source) {
      ensureOpen();
      if (!(source instanceof Uint8Array)) {
        throw new TypeError("OpfsBlockDevice write source must be a Uint8Array");
      }
      validateSpan(offset, source.byteLength, capacity, sectorSize, "write");
      if (source.byteLength === 0) {
        writes += 1;
        return 0;
      }
      const firstPage = Math.floor(offset / pageSize);
      const lastPage = Math.floor((offset + source.byteLength - 1) / pageSize);
      if (allPagesCached(firstPage, lastPage)) {
        return applyWrite(offset, source, true);
      }
      return ensurePagesLoaded(firstPage, lastPage).then(() => {
        ensureOpen();
        return applyWrite(offset, source, false);
      });
    },
    writeZeroes(offset, length) {
      ensureOpen();
      validateSpan(offset, length, capacity, sectorSize, "writeZeroes");
      if (length === 0) {
        writes += 1;
        return 0;
      }
      const firstPage = Math.floor(offset / pageSize);
      const lastPage = Math.floor((offset + length - 1) / pageSize);
      if (allPagesCached(firstPage, lastPage)) {
        return applyWriteZeroes(offset, length, true);
      }
      return ensurePagesLoaded(firstPage, lastPage).then(() => {
        ensureOpen();
        return applyWriteZeroes(offset, length, false);
      });
    },
    async flush() {
      ensureOpen();
      await flushInternal();
    },
    async close() {
      if (closed) return;
      try {
        await flushInternal();
      } finally {
        closed = true;
        if (syncHandle) {
          try {
            syncHandle.close();
          } finally {
            syncHandle = null;
          }
        }
        pageCache.clear();
      }
    },
    getStats() {
      let dirtyPageCount = 0;
      for (const entry of pageCache.values()) {
        if (entry.dirty) {
          dirtyPageCount += 1;
        }
      }
      return {
        name,
        capacity,
        sectorSize,
        pageSize,
        maxCachedBytes,
        backend,
        seededFromInitial,
        closed,
        cachedPages: pageCache.size,
        dirtyPageCount,
        dirtySectorCount: dirtySectors.size,
        evictions,
        cacheHits,
        cacheMisses,
        reads,
        writes,
        flushes,
        bytesRead,
        bytesWritten,
      };
    },
  };
}
