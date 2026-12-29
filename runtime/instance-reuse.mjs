// SPDX-License-Identifier: MIT

function readUleb(bytes, state) {
  let value = 0;
  let scale = 1;
  for (let count = 0; count < 8; ++count) {
    if (state.offset >= state.end) throw Error('truncated wasm integer');
    const byte = bytes[state.offset++];
    value += (byte & 0x7f) * scale;
    if (!Number.isSafeInteger(value)) throw Error('oversized wasm integer');
    if ((byte & 0x80) === 0) return value;
    scale *= 128;
  }
  throw Error('invalid wasm integer');
}

function skipBytes(state, count) {
  if (!Number.isSafeInteger(count) || count < 0 || state.offset + count > state.end)
    throw Error('truncated wasm section');
  state.offset += count;
}

function skipName(bytes, state) {
  skipBytes(state, readUleb(bytes, state));
}

function skipSignedLeb(bytes, state) {
  for (let count = 0; count < 10; ++count) {
    if (state.offset >= state.end) throw Error('truncated wasm signed integer');
    if ((bytes[state.offset++] & 0x80) === 0) return;
  }
  throw Error('invalid wasm signed integer');
}

function skipConstExpression(bytes, state) {
  while (state.offset < state.end) {
    const opcode = bytes[state.offset++];
    if (opcode === 0x0b) return;
    if (opcode === 0x41 || opcode === 0x42 || opcode === 0x23 || opcode === 0xd2) {
      skipSignedLeb(bytes, state);
    } else if (opcode === 0x43) skipBytes(state, 4);
    else if (opcode === 0x44) skipBytes(state, 8);
    else if (opcode === 0xd0) skipSignedLeb(bytes, state);
    else throw Error(`unsupported wasm global initializer opcode 0x${opcode.toString(16)}`);
  }
  throw Error('unterminated wasm constant expression');
}

function skipLimits(bytes, state) {
  const flags = readUleb(bytes, state);
  const width64 = (flags & 0x04) !== 0;
  const min = readUleb(bytes, state);
  if (flags & 0x01) readUleb(bytes, state);
  return {shared: (flags & 0x02) !== 0, min, width64};
}

// Instance reuse is safe only when execution has no mutable state owned by an
// instance. Imported guest memory and host functions remain the same objects
// across a slot install; module-private globals, memories, tables, start code,
// and data initializers are rejected conservatively.
export function inspectInstanceReuse(bytes, module, sharedMemory) {
  const result = {
    safe: false,
    reason: 'malformed-or-unsupported',
    importedMemories: 0,
    importedSharedMemories: 0,
    importedGlobals: 0,
    importedMutableGlobals: 0,
    importedTables: 0,
    importedTags: 0,
    definedTables: 0,
    definedMemories: 0,
    definedGlobals: 0,
    mutableGlobals: 0,
    hasStart: false,
    hasElements: false,
    hasData: false,
  };
  try {
    if (!(bytes instanceof Uint8Array) || bytes.length < 8 ||
        bytes[0] !== 0 || bytes[1] !== 0x61 || bytes[2] !== 0x73 || bytes[3] !== 0x6d ||
        bytes[4] !== 1 || bytes[5] !== 0 || bytes[6] !== 0 || bytes[7] !== 0)
      throw Error('invalid wasm header');
    const sections = new Map();
    let offset = 8;
    while (offset < bytes.length) {
      const id = bytes[offset++];
      const state = {offset, end: bytes.length};
      const size = readUleb(bytes, state);
      const end = state.offset + size;
      if (end > bytes.length || (id !== 0 && sections.has(id))) throw Error('invalid wasm section boundary');
      if (id !== 0) sections.set(id, {offset: state.offset, end});
      offset = end;
    }

    const imports = sections.get(2);
    if (imports) {
      const state = {...imports};
      const count = readUleb(bytes, state);
      for (let i = 0; i < count; ++i) {
        skipName(bytes, state);
        skipName(bytes, state);
        if (state.offset >= state.end) throw Error('truncated wasm import');
        const kind = bytes[state.offset++];
        if (kind === 0) readUleb(bytes, state);
        else if (kind === 1) {
          skipBytes(state, 1);
          skipLimits(bytes, state);
          ++result.importedTables;
        } else if (kind === 2) {
          const limits = skipLimits(bytes, state);
          ++result.importedMemories;
          if (limits.shared) ++result.importedSharedMemories;
        } else if (kind === 3) {
          skipBytes(state, 1);
          if (state.offset >= state.end) throw Error('truncated wasm global import');
          const mutable = bytes[state.offset++];
          ++result.importedGlobals;
          if (mutable) ++result.importedMutableGlobals;
        } else if (kind === 4) {
          skipBytes(state, 1);
          readUleb(bytes, state);
          ++result.importedTags;
        } else throw Error('unknown wasm import kind');
      }
      if (state.offset !== state.end) throw Error('trailing wasm import bytes');
    }

    const tables = sections.get(4);
    if (tables) result.definedTables = readUleb(bytes, {...tables});
    const memories = sections.get(5);
    if (memories) result.definedMemories = readUleb(bytes, {...memories});
    const globals = sections.get(6);
    if (globals) {
      const state = {...globals};
      result.definedGlobals = readUleb(bytes, state);
      for (let i = 0; i < result.definedGlobals; ++i) {
        skipBytes(state, 1);
        if (state.offset >= state.end) throw Error('truncated wasm global');
        const mutable = bytes[state.offset++];
        if (mutable) ++result.mutableGlobals;
        skipConstExpression(bytes, state);
      }
      if (state.offset !== state.end) throw Error('trailing wasm global bytes');
    }
    result.hasStart = sections.has(8);
    result.hasElements = sections.has(9);
    result.hasData = sections.has(11);

    const importsList = WebAssembly.Module.imports(module);
    if (importsList.some(item => item.kind === 'global' || item.kind === 'table' || item.kind === 'tag')) {
      result.reason = 'stateful-import';
      return result;
    }
    if (importsList.some(item => item.kind !== 'function' && item.kind !== 'memory')) {
      result.reason = 'malformed-or-unsupported';
      return result;
    }
    if (result.importedGlobals || result.importedTables || result.importedTags) {
      result.reason = 'stateful-import';
      return result;
    }
    if (result.mutableGlobals) {
      result.reason = 'mutable-private-global';
      return result;
    }
    if (result.definedTables || result.definedMemories) {
      result.reason = 'private-table-or-memory';
      return result;
    }
    if (result.hasStart || result.hasElements || result.hasData) {
      result.reason = 'initializer-or-private-segment';
      return result;
    }
    if (result.importedMemories > 1 ||
        (result.importedMemories === 1 &&
          (result.importedSharedMemories !== 1 || !sharedMemory))) {
      result.reason = 'memory-import-not-shared';
      return result;
    }
    result.safe = true;
    result.reason = 'stateless-instance';
    return result;
  } catch {
    result.reason = 'malformed-or-unsupported';
    return result;
  }
}

// The single-block compiler uses private mutable i64 inline-cache cells,
// each initialized to 2^32 (not zero). Only admit that exact representation.
// Append a private reset function without renumbering any existing index
// or changing the guest entry, imports, initializers or function bodies.
const MIC_CELL = [0x7e, 1, 0x42, 0x80, 0x80, 0x80, 0x80, 0x10, 0x0b];

function micPlan(bytes, module, state, sharedMemory, boundTailTable) {
  // Single-CPU kernels bind an unshared env.memory. Its owner is still
  // the fixed host, and a memory defined by the module is never eligible.
  if (!state.mutableGlobals || state.importedGlobals || state.importedTags ||
      state.importedTables > 1 || (state.importedTables && !boundTailTable) ||
      state.mutableGlobals !== state.definedGlobals || state.definedGlobals > 32 ||
      state.importedMemories !== 1 || state.importedSharedMemories !== Number(sharedMemory) ||
      state.definedTables || state.definedMemories || state.hasStart ||
      state.hasElements || state.hasData) return null;
  // A shared tail table is owned by this binder, not the instance. Only
  // the exact table captured by its fixed import bag can be reused.
  let importedFunctions = 0;
  for (const {kind, name, module: ns} of WebAssembly.Module.imports(module)) {
    if (ns !== 'env') return null;
    if (kind === 'memory' && name === 'memory') continue;
    if (kind === 'function' && name.startsWith('Wafex')) {
      ++importedFunctions;
      continue;
    }
    if (kind === 'table' && boundTailTable && name === '__indirect_function_table') continue;
    return null;
  }
  const cursor = {offset: 8, end: bytes.length};
  const count = state.definedGlobals;
  const vectors = [];
  while (cursor.offset < bytes.length) {
    const at = cursor.offset;
    const id = bytes[cursor.offset++];
    if (![0, 1, 2, 3, 6, 7, 10].includes(id)) return null;
    const size = readUleb(bytes, cursor);
    const pos = cursor.offset;
    skipBytes(cursor, size);
    if (id === 1 || id === 3 || id === 7 || id === 10) {
      const body = {offset: pos, end: cursor.offset};
      const length = readUleb(bytes, body);
      vectors.push({id, at, length, ...body});
    }
    if (id === 6) {
      if (size !== 1 + count * MIC_CELL.length || bytes[pos] !== count) return null;
      for (let i = 0; i < count * MIC_CELL.length; ++i)
        if (bytes[pos + 1 + i] !== MIC_CELL[i % MIC_CELL.length]) return null;
    }
    if (id === 7) {
      // One function export named run, no globals exposed by the input.
      if (size < 7 || bytes[pos] !== 1 || bytes[pos + 1] !== 3 ||
          bytes[pos + 2] !== 114 || bytes[pos + 3] !== 117 ||
          bytes[pos + 4] !== 110 || bytes[pos + 5] !== 0) return null;
    }
  }
  if (vectors.length !== 4) return null;
  return {bytes, vectors, count, importedFunctions};
}

function uleb(n) {
  return n < 128 ? [n] : [(n & 127) | 128, ...uleb(n >>> 7)];
}

function withMicReset({bytes, vectors, count, importedFunctions}) {
  const [types, functions] = vectors;
  const body = [0]; // no locals
  const init = MIC_CELL.slice(2, -1);
  for (let i = 0; i < count; ++i) body.push(...init, 0x24, i); // i64.const sentinel, global.set
  body.push(0x0b);
  const additions = [
    [0x60, 0, 0], // () -> ()
    uleb(types.length),
    [1, 114, 0, ...uleb(importedFunctions + functions.length)], // export "r"
    [...uleb(body.length), ...body],
  ];
  // Grow each vector by one. Preserve custom sections and handle both count
  // and section-size LEB boundaries; never spread the original code bytes.
  const parts = [];
  let cursor = 0;
  for (const [i, {id, at, length, offset, end}] of vectors.entries()) {
    const items = uleb(length + 1);
    const size = items.length + end - offset + additions[i].length;
    parts.push(bytes.subarray(cursor, at), [id, ...uleb(size), ...items],
               bytes.subarray(offset, end), additions[i]);
    cursor = end;
  }
  parts.push(bytes.subarray(cursor));
  const copy = new Uint8Array(parts.reduce((sum, part) => sum + part.length, 0));
  let pos = 0;
  for (const part of parts) {
    copy.set(part, pos);
    pos += part.length;
  }
  return new WebAssembly.Module(copy);
}

export function createBoundedInstanceReuse({maxEntries = 256, resetMIC = false, boundTailTable = false,
  reuseBurstInstances = false} = {}) {
  if (!Number.isSafeInteger(maxEntries) || maxEntries < 1 || maxEntries > 4096)
    throw new RangeError('maxEntries must be an integer from 1 to 4096');
  // By default one idle instance per module. The verdict doubles as the
  // list node, so a hot free/acquire cycle needs no Map deletion.
  let oldest = null;
  let newest = null;
  let verdicts = new WeakMap();
  const resets = new WeakMap();
  let hasResets = false;
  const burst = reuseBurstInstances === true;
  let burstRecords = burst ? new WeakMap() : null;
  // The most recent checkout can be returned without looking up either its
  // module or its reset. Other concurrent checkouts still use the weak maps.
  let checkoutModule = null, checkoutState = null;
  let checkoutInstance = null, checkoutReset = null;

  function forgetCheckout() {
    checkoutModule = checkoutState = checkoutInstance = checkoutReset = null;
  }

  function rememberCheckout(module, state, instance, reset) {
    checkoutModule = module;
    checkoutState = state;
    checkoutInstance = instance;
    checkoutReset = reset;
  }
  const stats = {
    deferredAudits: 0, micCandidates: 0, micPromotions: 0, micResetHits: 0, micFailures: 0,
    enabled: true, maxEntries, entries: 0, peakEntries: 0, hits: 0, misses: 0,
    evictions: 0, auditedSafe: 0, skippedUnsafe: 0, mutablePrivateGlobals: 0,
    mutablePrivateGlobalCount: 0, mutableImportedGlobalCount: 0,
    statefulImports: 0, privateTableOrMemory: 0, initializerOrPrivateSegment: 0,
    memoryImportNotShared: 0, malformedOrUnsupported: 0, clears: 0, clearedEntries: 0,
    reuseBurstInstances: burst, burstAdmissions: 0, burstHits: 0,
  };

  function verdict(module, bytes, sharedMemory, owned) {
    let state = verdicts.get(module);
    // During the trial, do not parse or reflect on the long tail of
    // one-use modules. The cache already owns this exact miss snapshot.
    if (resetMIC && !state && owned) {
      state = {pending:bytes, uses:0};
      verdicts.set(module, state);
      ++stats.deferredAudits;
    }
    if (state?.pending) {
      if (++state.uses < 4) return state;
      bytes = state.pending;
      owned = true;
      state = null;
    }
    if (!state) {
      state = inspectInstanceReuse(bytes, module, sharedMemory);
      // Only the original private miss ticket is tied to the compiled
      // module. Never inspect a shared staging span to authorize a reset.
      if (resetMIC && owned && (state.reason === 'mutable-private-global' ||
          state.reason === 'stateful-import')) {
        state.mic = micPlan(bytes, module, state, sharedMemory, boundTailTable);
        if (state.mic) ++stats.micCandidates;
      }
      state.prev = state.next = state.idle = state.idleReset = null;
      if (burst && (state.safe || state.mic)) {
        state.primary = null;
        state.burstToken = {};
      }
      verdicts.set(module, state);
      if (state.safe) ++stats.auditedSafe;
      else if (!state.mic) {
        ++stats.skippedUnsafe;
        stats.mutablePrivateGlobalCount += state.mutableGlobals;
        stats.mutableImportedGlobalCount += state.importedMutableGlobals;
        const key = state.reason === 'mutable-private-global' ? 'mutablePrivateGlobals'
          : state.reason === 'stateful-import' ? 'statefulImports'
          : state.reason === 'private-table-or-memory' ? 'privateTableOrMemory'
          : state.reason === 'initializer-or-private-segment' ? 'initializerOrPrivateSegment'
          : state.reason === 'memory-import-not-shared' ? 'memoryImportNotShared'
          : 'malformedOrUnsupported';
        ++stats[key];
      }
    }
    return state;
  }

  function remove(state) {
    const instance = state.idle;
    if (state.prev) state.prev.next = state.next;
    else oldest = state.next;
    if (state.next) state.next.prev = state.prev;
    else newest = state.prev;
    state.prev = state.next = state.idle = state.idleReset = null;
    --stats.entries;
    return instance;
  }

  // In burst mode each idle instance is a node in the global LRU and in its
  // module's idle list. Active records retain neither list nor verdict.
  function removeBurst(record) {
    const state = record.state;
    if (record.modulePrev) record.modulePrev.moduleNext = record.moduleNext;
    else state.idle = record.moduleNext;
    if (record.moduleNext) record.moduleNext.modulePrev = record.modulePrev;
    if (state.primary === record) state.primary = null;
    if (record.prev) record.prev.next = record.next;
    else oldest = record.next;
    if (record.next) record.next.prev = record.prev;
    else newest = record.prev;
    const instance = record.instance;
    record.state = record.instance = record.owner = record.prev = record.next = null;
    record.modulePrev = record.moduleNext = null;
    record.status = 2;
    --stats.entries;
    return instance;
  }

  function registerBurst(instance, state, reset, generation, owner) {
    if ((typeof instance !== 'object' && typeof instance !== 'function') || instance === null)
      return;
    const previous = burstRecords.get(instance);
    if (previous) {
      // A callback returned an instance already owned by this pool. Remove
      // any idle copy and invalidate the outstanding lease.
      if (previous.status === 1) removeBurst(previous);
      previous.status = 2;
      previous.owner = null;
      throw Error('instantiate returned an owned instance');
    }
    if (generation !== burstRecords) return;
    burstRecords.set(instance, {token:state.burstToken, reset, status:0, owner,
      state:null, instance:null, prev:null, next:null, modulePrev:null, moduleNext:null});
  }

  function acquireBurst(module, bytes, sharedMemory, instantiate, owned, owner) {
    const generation = burstRecords;
    const state = verdict(module, bytes, sharedMemory, owned);
    if (!state.safe && !state.mic) return instantiate(module);
    if (state.idle) {
      // Prefer the instance a single-slot pool would have retained. A hit
      // with no primary is served by an additional idle instance.
      const extra = state.primary === null;
      const record = state.primary ?? state.idle;
      const instance = removeBurst(record);
      const reset = record.reset;
      if (reset) {
        reset();
        ++stats.micResetHits;
      }
      if (generation === burstRecords) {
        record.status = 0;
        record.owner = owner;
      }
      ++stats.hits;
      if (extra) ++stats.burstHits;
      return instance;
    }
    ++stats.misses;
    const plan = state.mic;
    let compiled = module;
    if (plan) {
      try {
        if (!plan.compiled) {
          plan.compiled = withMicReset(plan);
          plan.bytes = null;
          ++stats.micPromotions;
        }
      } catch {
        ++stats.micFailures;
        state.mic = null;
        return instantiate(module);
      }
      compiled = plan.compiled;
    }
    const instance = instantiate(compiled);
    const reset = plan ? instance?.exports?.r : null;
    if (plan && (typeof reset !== 'function' || reset.length !== 0)) {
      ++stats.micFailures;
      if (generation === burstRecords) while (state.idle) removeBurst(state.idle);
      state.mic = null;
      throw Error('invalid MIC reset');
    }
    registerBurst(instance, state, reset, generation, owner);
    return instance;
  }

  function releaseBurst(module, instance, owner) {
    const state = verdicts.get(module);
    if (!state || (!state.safe && !state.mic)) return false;
    const record = burstRecords.get(instance);
    if (!record || record.token !== state.burstToken || record.status !== 0 ||
        record.owner !== owner ||
        (!state.safe && !record.reset)) return false;
    if (stats.entries >= maxEntries) {
      removeBurst(oldest);
      ++stats.evictions;
    }
    if (state.idle) ++stats.burstAdmissions;
    record.status = 1;
    record.owner = null;
    record.state = state;
    record.instance = instance;
    record.moduleNext = state.idle;
    if (state.idle) state.idle.modulePrev = record;
    state.idle = record;
    if (!state.primary) state.primary = record;
    record.prev = newest;
    if (newest) newest.next = record;
    else oldest = record;
    newest = record;
    ++stats.entries;
    stats.peakEntries = Math.max(stats.peakEntries, stats.entries);
    return true;
  }

  function acquire(module, bytes, sharedMemory, instantiate, owned = false, owner = null) {
    if (typeof instantiate !== 'function') throw new TypeError('instantiate must be a function');
    if (burst) {
      // A fresh owner per checkout distinguishes a late duplicate release
      // from the current use of the same instance.
      if (owner === null || typeof owner !== 'object') throw new TypeError('burst checkout needs an owner');
      return acquireBurst(module, bytes, sharedMemory, instantiate, owned, owner);
    }
    // A new checkout supersedes the fast slot. Older instances remain valid
    // through the weak maps, including when the same module is in use twice.
    if (checkoutState) forgetCheckout();
    const state = verdict(module, bytes, sharedMemory, owned);
    if (!state.safe && !state.mic) return instantiate(module);
    if (state.idle) {
      const reset = state.idleReset;
      const instance = remove(state);
      if (reset) {
        reset();
        ++stats.micResetHits;
      }
      rememberCheckout(module, state, instance, reset);
      ++stats.hits;
      return instance;
    }
    ++stats.misses;
    const plan = state.mic;
    if (plan) {
      try {
        if (!plan.compiled) {
          plan.compiled = withMicReset(plan);
          plan.bytes = null;
          ++stats.micPromotions;
        }
        const instance = instantiate(plan.compiled);
        const reset = instance.exports.r;
        if (typeof reset !== 'function' || reset.length !== 0) throw Error('invalid MIC reset');
        resets.set(instance, reset);
        hasResets = true;
        rememberCheckout(module, state, instance, reset);
        return instance;
      } catch {
        ++stats.micFailures;
        state.mic = null;
      }
    }
    return instantiate(module);
  }

  function release(module, instance, owner = null) {
    if (burst) return releaseBurst(module, instance, owner);
    const recent = checkoutState !== null && checkoutInstance === instance;
    const state = recent && checkoutModule === module ? checkoutState : verdicts.get(module);
    if (!state || state.idle || (!state.safe && !state.mic)) return false;
    // Keep the exact verified reset with the idle instance. The fallback
    // also preserves the old behavior for older or externally supplied
    // instances, including a MIC instance returned under a safe verdict.
    const reset = recent ? checkoutReset : hasResets ? resets.get(instance) : null;
    if (!state.safe && !reset) return false;
    if (recent) forgetCheckout();
    if (stats.entries >= maxEntries) {
      remove(oldest);
      ++stats.evictions;
    }
    state.idle = instance;
    state.idleReset = reset;
    state.prev = newest;
    if (newest) newest.next = state;
    else oldest = state;
    newest = state;
    ++stats.entries;
    stats.peakEntries = Math.max(stats.peakEntries, stats.entries);
    return true;
  }

  function clear() {
    stats.clearedEntries += stats.entries;
    ++stats.clears;
    oldest = newest = null;
    forgetCheckout();
    verdicts = new WeakMap();
    if (burst) burstRecords = new WeakMap();
    stats.entries = 0;
  }

  return {acquire, release, clear, snapshot: () => ({...stats})};
}
