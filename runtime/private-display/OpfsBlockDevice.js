// SPDX-License-Identifier: MIT

function toUint8Array(value) {
  if (value === null || value === undefined) return null;
  if (value instanceof Uint8Array) return value;
  if (ArrayBuffer.isView(value)) {
    return new Uint8Array(value.buffer, value.byteOffset, value.byteLength);
  }
  if (value instanceof ArrayBuffer) {
    return new Uint8Array(value);
  }
  throw new TypeError("OpfsBlockDevice initialImage must be a Uint8Array or ArrayBuffer");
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
    storageRoot = null,
    sectorSize = 512,
    reset = false,
  } = options;

  if (typeof name !== "string" || name.length === 0) {
    throw new TypeError("OpfsBlockDevice name must be a non-empty string");
  }
  if (!Number.isSafeInteger(sectorSize) || sectorSize <= 0) {
    throw new RangeError("OpfsBlockDevice sectorSize must be a positive integer");
  }

  const seedBytes = toUint8Array(initialImage);
  const capacity = requestedCapacity ?? seedBytes?.byteLength;
  if (!Number.isSafeInteger(capacity) || capacity <= 0 || capacity % sectorSize !== 0) {
    throw new RangeError(`OpfsBlockDevice capacity must be a positive multiple of ${sectorSize}`);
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
  let cache = new Uint8Array(capacity);
  let syncHandle = null;
  let backend = "writable-stream";
  let seededFromInitial = false;

  if (typeof fileHandle.createSyncAccessHandle === "function") {
    backend = "sync-access-handle";
    syncHandle = await fileHandle.createSyncAccessHandle();
    const existingSize = syncHandle.getSize();
    if (!reset && existingSize === capacity) {
      syncHandle.read(cache, { at: 0 });
    } else {
      syncHandle.truncate(capacity);
      if (seedBytes !== null) {
        cache.set(seedBytes, 0);
        seededFromInitial = true;
      }
      syncHandle.write(cache, { at: 0 });
      syncHandle.flush();
    }
  } else {
    const file = await fileHandle.getFile();
    if (!reset && file.size === capacity) {
      const existing = new Uint8Array(await file.arrayBuffer());
      cache.set(existing, 0);
    } else {
      if (seedBytes !== null) {
        cache.set(seedBytes, 0);
        seededFromInitial = true;
      }
      const writable = await fileHandle.createWritable();
      try {
        await writable.write(cache.slice());
      } finally {
        await writable.close();
      }
    }
  }

  const dirtySectors = new Set();
  let closed = false;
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

  async function flushInternal() {
    if (dirtySectors.size === 0) {
      if (syncHandle) {
        syncHandle.flush();
      }
      flushes += 1;
      return;
    }

    const sorted = Array.from(dirtySectors).sort((a, b) => a - b);
    if (syncHandle) {
      for (const sector of sorted) {
        const offset = sector * sectorSize;
        syncHandle.write(cache.subarray(offset, offset + sectorSize), { at: offset });
      }
      syncHandle.flush();
    } else {
      const writable = await fileHandle.createWritable({ keepExistingData: true });
      try {
        let spanStart = sorted[0];
        let spanEnd = sorted[0] + 1;
        for (let i = 1; i <= sorted.length; i++) {
          if (i < sorted.length && sorted[i] === spanEnd) {
            spanEnd += 1;
            continue;
          }
          const offset = spanStart * sectorSize;
          const length = (spanEnd - spanStart) * sectorSize;
          await writable.write({
            type: "write",
            position: offset,
            data: cache.slice(offset, offset + length),
          });
          if (i < sorted.length) {
            spanStart = sorted[i];
            spanEnd = sorted[i] + 1;
          }
        }
      } finally {
        await writable.close();
      }
    }
    dirtySectors.clear();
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
      if (target.byteLength > 0) {
        target.set(cache.subarray(offset, offset + target.byteLength));
      }
      reads += 1;
      bytesRead += target.byteLength;
      return target.byteLength;
    },
    write(offset, source) {
      ensureOpen();
      if (!(source instanceof Uint8Array)) {
        throw new TypeError("OpfsBlockDevice write source must be a Uint8Array");
      }
      validateSpan(offset, source.byteLength, capacity, sectorSize, "write");
      if (source.byteLength > 0) {
        cache.set(source, offset);
        const startSector = offset / sectorSize;
        const sectorCount = source.byteLength / sectorSize;
        for (let i = 0; i < sectorCount; i++) {
          dirtySectors.add(startSector + i);
        }
      }
      writes += 1;
      bytesWritten += source.byteLength;
      return source.byteLength;
    },
    writeZeroes(offset, length) {
      ensureOpen();
      validateSpan(offset, length, capacity, sectorSize, "writeZeroes");
      if (length > 0) {
        cache.fill(0, offset, offset + length);
        const startSector = offset / sectorSize;
        const sectorCount = length / sectorSize;
        for (let i = 0; i < sectorCount; i++) {
          dirtySectors.add(startSector + i);
        }
      }
      writes += 1;
      bytesWritten += length;
      return length;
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
        cache = null;
      }
    },
    getStats() {
      return {
        name,
        capacity,
        sectorSize,
        backend,
        seededFromInitial,
        closed,
        dirtySectorCount: dirtySectors.size,
        reads,
        writes,
        flushes,
        bytesRead,
        bytesWritten,
      };
    },
  };
}
