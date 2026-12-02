// SPDX-License-Identifier: MIT
import { inspectGeneratedCode } from "./GeneratedCodeModule.mjs";

/** Own raw generated code separately from the process dynamic-linker table.
 * maxSlots counts callable entries, excluding reserved null slot zero;
 * maxBytes bounds live input bytes, not engine native-code allocation.
 */
export class GeneratedCodeArena {
  #memory;
  #helpers;
  #table;
  #funcs = [null];
  #maxSlots;
  #maxBytes;
  #bytes = 0;
  #nextSlot = 1;
  #free = [];
  #leases = new Map();
  #active = 0;
  #closed = false;
  #codeCache = null;
  #importObject = null;
  #lastLease = null;
  #lastRecord = null;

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
    this.#importObject = Object.freeze({
      env: Object.freeze({
        ...imports,
        memory: this.#memory,
        __indirect_function_table: this.#table,
      }),
    });
  }

  publish(bytes, functionCount) {
    if (this.#closed) throw new Error("generated code arena is closed");
    if (!(bytes instanceof Uint8Array)) throw new TypeError("expected generated code bytes");
    if (
      !Number.isSafeInteger(functionCount) ||
      functionCount <= 0 ||
      functionCount > this.#maxSlots
    )
      throw new RangeError("invalid generated function count");
    if (bytes.byteLength > this.#maxBytes - this.#bytes)
      throw new RangeError("generated code byte capacity exceeded");
    const freeIndex = this.#free.findIndex((range) => range.count >= functionCount);
    const firstSlot = freeIndex < 0 ? this.#nextSlot : this.#free[freeIndex].first;
    if (functionCount > this.#maxSlots + 1 - firstSlot)
      throw new RangeError("generated code slot capacity exceeded");

    // Neither the caller's view nor an admission-only module is retained.
    const isShared =
      typeof SharedArrayBuffer !== "undefined" && bytes.buffer instanceof SharedArrayBuffer;
    const candidateBytes = isShared ? new Uint8Array(bytes) : bytes;
    const byteLength = candidateBytes.byteLength;
    let module;
    if (this.#codeCache) {
      module = this.#codeCache.getOrCompile(candidateBytes, {
        takeOwnership: isShared,
        beforeCompile: (owned) => inspectGeneratedCode(owned, functionCount),
      });
    } else {
      const ownedBytes = isShared ? candidateBytes : new Uint8Array(candidateBytes);
      inspectGeneratedCode(ownedBytes, functionCount);
      module = new WebAssembly.Module(ownedBytes);
    }
    const instance = new WebAssembly.Instance(module, this.#importObject);
    const end = firstSlot + functionCount;
    const lease = Object.freeze({ firstSlot, functionCount });
    const record = { firstSlot, functionCount, bytes: byteLength };
    let installed = 0;
    try {
      this.#leases.set(lease, record);
      this.#lastLease = lease;
      this.#lastRecord = record;
      const currentLength = BigInt(this.#table.length);
      const requiredLength = BigInt(end);
      if (requiredLength > currentLength) {
        const maximumLength = BigInt(this.#maxSlots) + 1n;
        let capacity = currentLength * 2n;
        if (capacity < requiredLength) capacity = requiredLength;
        if (capacity > maximumLength) capacity = maximumLength;
        // Spare entries stay null. Only the slots installed below are leased.
        this.#table.grow(capacity - currentLength, null);
      }
      for (; installed < functionCount; installed++) {
        const fn = instance.exports[`b${installed}`];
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
    return lease;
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
    }
  }

  release(lease) {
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
    const range = { first: record.firstSlot, count: record.functionCount };
    let index = this.#free.findIndex((entry) => entry.first > range.first);
    if (index < 0) index = this.#free.length;
    this.#free.splice(index, 0, range);
    if (index > 0) {
      const previous = this.#free[index - 1];
      if (previous.first + previous.count === range.first) {
        previous.count += range.count;
        this.#free.splice(index, 1);
        index--;
      }
    }
    const merged = this.#free[index];
    const next = this.#free[index + 1];
    if (next && merged.first + merged.count === next.first) {
      merged.count += next.count;
      this.#free.splice(index + 1, 1);
    }
    const last = this.#free.at(-1);
    if (last && last.first + last.count === this.#nextSlot) {
      this.#nextSlot = last.first;
      this.#free.pop();
    }
    return true;
  }

  close() {
    if (this.#active !== 0) throw new Error("cannot close generated code arena during invocation");
    if (this.#closed) return;
    for (const record of this.#leases.values())
      for (let index = 0; index < record.functionCount; index++)
        this.#table.set(BigInt(record.firstSlot + index), null);
    this.#leases.clear();
    this.#lastLease = null;
    this.#lastRecord = null;
    this.#importObject = null;
    this.#free.length = 0;
    this.#bytes = 0;
    this.#memory = null;
    this.#helpers = null;
    this.#table = null;
    this.#funcs = null;
    this.#closed = true;
  }
}
