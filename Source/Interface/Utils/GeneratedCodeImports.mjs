// SPDX-License-Identifier: MIT

import { GeneratedCodeArena } from "./GeneratedCodeArena.mjs";

const maxArenaId = 0x7fffffff;
const maxGeneration = 0xffffffff;

function generationKey(value) {
  // Wasm i32 crosses the JS boundary as a signed Number. The caller stores
  // generation numbers as uint32_t.
  if (!Number.isInteger(value) || value < -0x80000000 || value > maxGeneration) return undefined;
  return value >>> 0;
}

/**
 * A private import adapter for a fixed process memory. The slot and byte
 * limits apply to each arena, and maxArenas bounds the number of live arenas.
 */
export function createGeneratedCodeImports({ memory, helpers, maxSlots, maxBytes, maxArenas = 1 }) {
  if (!Number.isInteger(maxArenas) || maxArenas <= 0 || maxArenas > maxArenaId)
    throw new RangeError("invalid generated code arena capacity");
  const arenas = new Map();
  let nextId = 1;
  let activeInvocations = 0;
  let retired = false;

  function create() {
    if (retired || arenas.size >= maxArenas || nextId > maxArenaId) return 0;
    try {
      const arena = new GeneratedCodeArena({ memory, helpers, maxSlots, maxBytes });
      const id = nextId;
      arenas.set(id, { arena, active: 0, lastGeneration: -1, generations: new Map() });
      nextId++;
      return id;
    } catch {
      return 0;
    }
  }

  function destroy(id) {
    if (retired) return 0;
    const record = arenas.get(id);
    if (!record || record.active !== 0) return 0;
    record.arena.close();
    arenas.delete(id);
    return 1;
  }

  function publish(id, generation, bytes, size, count) {
    if (retired) return 0n;
    const record = arenas.get(id);
    const key = generationKey(generation);
    if (!record || key === undefined || key <= record.lastGeneration) return 0n;
    if (!Number.isInteger(count) || count <= 0 || count > maxArenaId) return 0n;
    if (typeof bytes !== "bigint" || typeof size !== "bigint" || bytes < 0n || size <= 0n)
      return 0n;
    if (size > BigInt(maxBytes)) return 0n;

    const buffer = memory.buffer;
    const capacity = BigInt(buffer.byteLength);
    if (bytes > capacity || size > capacity - bytes) return 0n;

    try {
      // Reserve the map entry before publishing the slots. The arena copies
      // the view synchronously and cannot execute module code in publish.
      record.generations.set(key, undefined);
      const view = new Uint8Array(buffer, Number(bytes), Number(size));
      const lease = record.arena.publish(view, count);
      record.generations.set(key, lease);
      record.lastGeneration = key;
      return BigInt(lease.firstSlot);
    } catch {
      record.generations.delete(key);
      return 0n;
    }
  }

  function release(id, generation) {
    if (retired) return 0;
    const record = arenas.get(id);
    const key = generationKey(generation);
    const lease = record?.generations.get(key);
    if (!lease || !record.arena.release(lease)) return 0;
    record.generations.delete(key);
    return 1;
  }

  function invoke(id, generation, ordinal, frame) {
    if (retired) throw new TypeError("unknown generated code arena or generation");
    const record = arenas.get(id);
    const lease = record?.generations.get(generationKey(generation));
    if (!lease) throw new TypeError("unknown generated code arena or generation");
    record.active++;
    activeInvocations++;
    try {
      return record.arena.invoke(lease, ordinal, frame);
    } finally {
      record.active--;
      if (--activeInvocations === 0 && retired) closeArenas();
    }
  }

  function closeArenas() {
    for (const record of arenas.values()) record.arena.close();
    arenas.clear();
  }

  // Exec can replace the instance from inside a generated call. Existing
  // invocations retain their tables until the whole call stack has unwound.
  function retire() {
    if (retired) return;
    retired = true;
    if (activeInvocations === 0) closeArenas();
  }

  function close() {
    if (activeInvocations !== 0) throw new Error("cannot close generated code imports during invocation");
    retire();
  }

  return { imports: { fex_jit_v1: { create, destroy, publish, release, invoke } }, close, retire };
}
