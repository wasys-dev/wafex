// SPDX-License-Identifier: MIT
import { inspectGeneratedCode } from "./GeneratedCodeModule.mjs";

const BLOCK_EXPORT_NAMES = Array.from({ length: 32 }, (_, i) => `b${i}`);
const nowMs = typeof performance?.now === "function" ? () => performance.now() : () => Date.now();
const HAS_SHARED_ARRAY_BUFFER = typeof SharedArrayBuffer !== "undefined";

/** Own raw generated code separately from the process dynamic-linker table.
 * maxSlots counts callable entries, excluding reserved null slot zero;
 * maxBytes bounds live input bytes, not engine native-code allocation.
 */
export class GeneratedCodeArena {
  #memory;
  #helpers;
  #table;
  #tableLength = 1;
  #funcs = [null];
  #maxSlots;
  #maxBytes;
  #bytes = 0;
  #nextSlot = 1;
  #free = [];
  #leases = new Map();
  #active = 0;
  #retired = false;
  #closed = false;
  #codeCache = null;
  #importObject = null;
  #lastLease = null;
  #lastRecord = null;
  #publishCount = 0;
  #publishFailures = 0;
  #releaseCount = 0;
  #totalPublishMs = 0;
  #pendingFunctionCount = 0;
  #cacheOptsOwned = null;
  #cacheOptsCopy = null;

  constructor({ memory, helpers = {}, maxSlots, maxBytes, codeCache = null }) {
    if (!(memory instanceof WebAssembly.Memory)) throw new TypeError("expected Wasm memory");
    if (!Number.isSafeInteger(maxSlots) || maxSlots <= 0 || maxSlots >= Number.MAX_SAFE_INTEGER)
      throw new RangeError("maxSlots must be a positive safe slot capacity");
    if (!Number.isSafeInteger(maxBytes) || maxBytes <= 0)
      throw new RangeError("maxBytes must be a positive safe byte capacity");
    if (helpers === null || typeof helpers !== "object")
      throw new TypeError("expected helpers object");
    if (Object.hasOwn(helpers, "memory") || Object.hasOwn(helpers, "__indirect_function_table"))
      throw new TypeError("helpers cannot override arena memory or table");
    const imports = Object.create(null);
    for (const [name, helper] of Object.entries(helpers)) {
      if (typeof helper !== "function") throw new TypeError(`helper ${name} must be a function`);
      imports[name] = helper;
    }
    this.#table = new WebAssembly.Table({
      element: "anyfunc",
      address: "i64",
      initial: 1n,
      maximum: BigInt(maxSlots) + 1n,
    });
    this.#memory = memory;
    this.#helpers = imports;
    this.#maxSlots = maxSlots;
    this.#maxBytes = maxBytes;
    this.#codeCache = codeCache ?? null;
    if (this.#codeCache) {
      const beforeCompile = (owned) => inspectGeneratedCode(owned, this.#pendingFunctionCount);
      this.#cacheOptsOwned = { takeOwnership: true, beforeCompile };
      this.#cacheOptsCopy = { takeOwnership: false, beforeCompile };
    }
    this.#importObject = Object.freeze({
      env: Object.freeze({
        ...imports,
        memory: this.#memory,
        __indirect_function_table: this.#table,
      }),
    });
  }

  publish(bytes, functionCount) {
    if (this.#closed || this.#retired) throw new Error("generated code arena is closed");
    if (!(bytes instanceof Uint8Array)) throw new TypeError("expected generated code bytes");
    if (
      !Number.isSafeInteger(functionCount) ||
      functionCount <= 0 ||
      functionCount > this.#maxSlots
    )
      throw new RangeError("invalid generated function count");
    if (bytes.byteLength > this.#maxBytes - this.#bytes)
      throw new RangeError("generated code byte capacity exceeded");
    const free = this.#free;
    let freeIndex = -1;
    for (let i = 0; i < free.length; i++) {
      if (free[i].count >= functionCount) {
        freeIndex = i;
        break;
      }
    }
    const firstSlot = freeIndex < 0 ? this.#nextSlot : free[freeIndex].first;
    if (functionCount > this.#maxSlots + 1 - firstSlot)
      throw new RangeError("generated code slot capacity exceeded");

    // Neither the caller's view nor an admission-only module is retained.
    const publishStart = nowMs();
    const isShared = HAS_SHARED_ARRAY_BUFFER && bytes.buffer instanceof SharedArrayBuffer;
    const candidateBytes = isShared ? new Uint8Array(bytes) : bytes;
    const byteLength = candidateBytes.byteLength;
    let lease;
    try {
      let module;
      if (this.#codeCache) {
        this.#pendingFunctionCount = functionCount;
        module = this.#codeCache.getOrCompile(
          candidateBytes,
          isShared ? this.#cacheOptsOwned : this.#cacheOptsCopy,
        );
      } else {
        const ownedBytes = isShared ? candidateBytes : new Uint8Array(candidateBytes);
        inspectGeneratedCode(ownedBytes, functionCount);
        module = new WebAssembly.Module(ownedBytes);
      }
      const instance = new WebAssembly.Instance(module, this.#importObject);
      const end = firstSlot + functionCount;
      lease = Object.freeze({ firstSlot, functionCount });
      const record = { firstSlot, functionCount, bytes: byteLength };
      let installed = 0;
      try {
        this.#leases.set(lease, record);
        this.#lastLease = lease;
        this.#lastRecord = record;
        const currentLength = this.#tableLength;
        if (end > currentLength) {
          const maximumLength = this.#maxSlots + 1;
          let capacity = currentLength * 2;
          if (capacity < end) capacity = end;
          if (capacity > maximumLength) capacity = maximumLength;
          // Spare entries stay null. Only the slots installed below are leased.
          this.#table.grow(BigInt(capacity - currentLength), null);
          this.#tableLength = capacity;
          this.#funcs.length = capacity;
          this.#funcs.fill(null, currentLength, capacity);
        }
        const exports = instance.exports;
        for (; installed < functionCount; installed++) {
          const exportName = installed < BLOCK_EXPORT_NAMES.length ? BLOCK_EXPORT_NAMES[installed] : `b${installed}`;
          const fn = exports[exportName];
          this.#table.set(BigInt(firstSlot + installed), fn);
          this.#funcs[firstSlot + installed] = fn;
        }
      } catch (error) {
        for (let index = 0; index < installed; index++) {
          this.#table.set(BigInt(firstSlot + index), null);
          this.#funcs[firstSlot + index] = null;
        }
        this.#leases.delete(lease);
        if (this.#lastLease === lease) {
          this.#lastLease = null;
          this.#lastRecord = null;
        }
        throw error;
      }

      if (freeIndex < 0) {
        this.#nextSlot = end;
      } else {
        const range = this.#free[freeIndex];
        range.first += functionCount;
        range.count -= functionCount;
        if (range.count === 0) this.#free.splice(freeIndex, 1);
      }
      this.#bytes += byteLength;
      this.#publishCount++;
      this.#totalPublishMs += Math.max(0, nowMs() - publishStart);
      return lease;
    } catch (error) {
      this.#publishFailures++;
      throw error;
    }
  }

  invoke(lease, ordinal, frame) {
    if (this.#closed) throw new Error("generated code arena is closed");
    let record;
    if (lease === this.#lastLease && this.#lastRecord !== null) {
      record = this.#lastRecord;
    } else {
      record = this.#leases.get(lease);
      if (!record) throw new TypeError("unknown or released generated code lease");
      this.#lastLease = lease;
      this.#lastRecord = record;
    }
    if (!Number.isSafeInteger(ordinal) || ordinal < 0 || ordinal >= record.functionCount)
      throw new RangeError("generated code ordinal is out of range");
    if (typeof frame !== "bigint") throw new TypeError("generated code frame must be i64");
    this.#active++;
    try {
      return this.#funcs[record.firstSlot + ordinal](frame);
    } finally {
      this.#active--;
      if (this.#active === 0 && this.#retired && !this.#closed) {
        this.close();
      }
    }
  }

  release(lease) {
    if (this.#closed) return false;
    const record = lease === this.#lastLease && this.#lastRecord !== null
      ? this.#lastRecord
      : this.#leases.get(lease);
    if (!record || this.#active !== 0) return false;
    if (lease === this.#lastLease) {
      this.#lastLease = null;
      this.#lastRecord = null;
    }
    for (let index = 0; index < record.functionCount; index++) {
      this.#table.set(BigInt(record.firstSlot + index), null);
      this.#funcs[record.firstSlot + index] = null;
    }
    this.#leases.delete(lease);
    this.#bytes -= record.bytes;
    const first = record.firstSlot;
    const count = record.functionCount;
    const free = this.#free;
    let index = free.length;
    for (let i = 0; i < free.length; i++) {
      if (free[i].first > first) {
        index = i;
        break;
      }
    }
    const prev = index > 0 ? free[index - 1] : null;
    const next = index < free.length ? free[index] : null;
    const mergePrev = prev !== null && prev.first + prev.count === first;
    const mergeNext = next !== null && first + count === next.first;
    if (mergePrev && mergeNext) {
      prev.count += count + next.count;
      free.splice(index, 1);
    } else if (mergePrev) {
      prev.count += count;
    } else if (mergeNext) {
      next.first = first;
      next.count += count;
    } else {
      free.splice(index, 0, { first, count });
    }
    const last = free.length > 0 ? free[free.length - 1] : null;
    if (last && last.first + last.count === this.#nextSlot) {
      this.#nextSlot = last.first;
      free.pop();
    }
    this.#releaseCount++;
    return true;
  }

  getStats() {
    return {
      liveLeases: this.#leases.size,
      liveBytes: this.#bytes,
      maxBytes: this.#maxBytes,
      nextSlot: this.#nextSlot,
      maxSlots: this.#maxSlots,
      freeRanges: this.#free.length,
      tableLength: this.#tableLength,
      active: this.#active,
      retired: this.#retired,
      closed: this.#closed,
      publishCount: this.#publishCount,
      publishFailures: this.#publishFailures,
      releaseCount: this.#releaseCount,
      totalPublishMs: this.#totalPublishMs,
      avgPublishMs: this.#publishCount > 0 ? this.#totalPublishMs / this.#publishCount : 0,
      codeCacheStats: this.#codeCache ? this.#codeCache.getStats() : null,
    };
  }

  retire() {
    if (this.#retired || this.#closed) return;
    this.#retired = true;
    if (this.#active === 0) {
      this.close();
    }
  }

  close() {
    if (this.#active !== 0) throw new Error("cannot close generated code arena during invocation");
    if (this.#closed) return;
    this.#retired = true;
    try {
      for (const record of this.#leases.values())
        for (let index = 0; index < record.functionCount; index++)
          this.#table.set(BigInt(record.firstSlot + index), null);
    } finally {
      this.#leases.clear();
      this.#lastLease = null;
      this.#lastRecord = null;
      this.#importObject = null;
      this.#free.length = 0;
      this.#bytes = 0;
      this.#tableLength = 0;
      this.#nextSlot = 1;
      this.#memory = null;
      this.#helpers = null;
      this.#table = null;
      this.#funcs = null;
      this.#codeCache = null;
      this.#cacheOptsOwned = null;
      this.#cacheOptsCopy = null;
      this.#closed = true;
    }
  }
}
