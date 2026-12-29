// SPDX-License-Identifier: MIT
import {canReuseLinkedGuestPC} from './linked-guest-pc.mjs';

// One cache per compiler instance. The caller must supply freshly authorized,
// non-shared snapshots and all effective compile options, including stagedP2.
// The caller owns code-page authorization, invalidation and dispatch.
// Across exec only emitted bytes and their proof survive, never a binding,
// table slot or authorization from the earlier address space.
const flags = [
  'mem32Table32', 'tailChaining', 'multiblock', 'hoistFastMem',
  'elideStraightlineBudgetCheck', 'inlineTlb', 'branchPage', 'compat32',
  'coldTrial', 'coldProbe', 'coldReadOnly', 'relocatablePC',
  'observeLinkedPC', 'stagedP2',
];
const names = new Set(['memoryPages', ...flags]);
const userLimit = 1n << 47n;

function optionsKey(options) {
  if (!options || typeof options !== 'object' ||
      ![Object.prototype, null].includes(Object.getPrototypeOf(options))) return null;
  const keys = Object.keys(options);
  if (keys.length !== names.size || keys.some(key => !names.has(key))) return null;
  const values = options;
  if (!Number.isSafeInteger(values.memoryPages) ||
      values.memoryPages < 1 || values.memoryPages > 262144 ||
      flags.some(key => typeof values[key] !== 'boolean') ||
      !values.relocatablePC || values.compat32 || values.coldTrial ||
      values.coldProbe || values.coldReadOnly || values.observeLinkedPC ||
      values.inlineTlb || values.elideStraightlineBudgetCheck || values.stagedP2 ||
      (values.branchPage && !values.multiblock)) return null;
  let mask = 0;
  for (let i = 0; i < flags.length; ++i) if (values[flags[i]]) mask |= 1 << i;
  return {values, key: values.memoryPages + ':' + mask};
}

function ownedBytes(value) {
  return value instanceof Uint8Array && value.buffer instanceof ArrayBuffer &&
    value.byteLength > 0;
}

function requestKey(pc, snapshot, limit, options) {
  if (typeof pc !== 'bigint' || pc <= 0n || pc >= userLimit ||
      !ownedBytes(snapshot) || snapshot.byteLength > 4096 ||
      (pc & 4095n) + BigInt(snapshot.byteLength) > 4096n ||
      pc + BigInt(snapshot.byteLength) > userLimit ||
      !Number.isSafeInteger(limit) || limit < 1) return null;
  const config = optionsKey(options);
  if (!config || limit > (config.values.multiblock ? 64 : 32)) return null;
  // The hash selects one candidate only. The proof and full bytes decide hits.
  let hash = 2166136261;
  // A request can contain a whole page. Compare the entire authorized
  // snapshot on a potential hit, but only hash the prefix on a miss.
  const prefix = Math.min(32, snapshot.length);
  for (let i = 0; i < prefix; ++i) hash = Math.imul(hash ^ snapshot[i], 16777619) >>> 0;
  const key = Number(pc & 4095n) + ':' + limit + ':' + config.key + ':' +
    snapshot.length + ':' + hash;
  return {key, config: config.values};
}

function proofAt(proof, pc) {
  return Object.freeze({
    entryPC: pc,
    exitOffset: proof.exitOffset,
    memoryPages: proof.memoryPages,
    mem32Table32: proof.mem32Table32,
    options: proof.options,
  });
}

export function createLinkedBlockReuse({maxBytes = 8 * 1024 * 1024, maxEntries = 4096} = {}) {
  if (!Number.isSafeInteger(maxBytes) || maxBytes < 0 ||
      !Number.isSafeInteger(maxEntries) || maxEntries < 0) {
    throw new RangeError('expected nonnegative safe cache limits');
  }
  const entries = new Map(); // oldest first, one candidate per hash bucket
  let bytes = 0, lookups = 0, hits = 0, misses = 0, stored = 0;
  let rejected = 0, evictions = 0, collisions = 0;
  function remove(key, entry) {
    entries.delete(key);
    bytes -= entry.cost;
  }
  function touch(key, entry) {
    entries.delete(key);
    entries.set(key, entry);
  }
  const stats = Object.freeze({
    get entries() { return entries.size; },
    get bytes() { return bytes; },
    get lookups() { return lookups; },
    get hits() { return hits; },
    get misses() { return misses; },
    get stored() { return stored; },
    get rejected() { return rejected; },
    get evictions() { return evictions; },
    get collisions() { return collisions; },
    maxBytes, maxEntries,
  });

  function lookup(pc, snapshot, limit, options) {
    ++lookups;
    const request = requestKey(pc, snapshot, limit, options);
    const entry = request && entries.get(request.key);
    if (!entry || !canReuseLinkedGuestPC(entry.proof, entry.snapshot, pc, snapshot, request.config)) {
      ++misses;
      if (entry) ++collisions;
      return null;
    }
    touch(request.key, entry);
    ++hits;
    // No compiler request number, heap size, or other stale PC telemetry.
    // decodedBytes replaces the compiler's last-decoded-bytes side channel.
    return {
      block: Uint8Array.from(entry.block),
      decodedBytes: entry.decodedBytes,
      telemetry: {decoded: entry.decoded, blocks: 1, postRA: true},
      relocatablePC: proofAt(entry.proof, pc),
    };
  }

  function remember(pc, snapshot, limit, options, result) {
    if (!result?.relocatablePC) {
      ++rejected;
      return false;
    }
    const request = requestKey(pc, snapshot, limit, options);
    const proof = result?.relocatablePC;
    const block = result?.block;
    const decoded = result?.telemetry?.decoded;
    const decodedBytes = result?.decodedBytes;
    if (!request || !maxEntries || !proof || proof.entryPC !== pc ||
        !ownedBytes(block) || block.length < 8 ||
        block[0] !== 0 || block[1] !== 97 || block[2] !== 115 || block[3] !== 109 ||
        block[4] !== 1 || block[5] !== 0 || block[6] !== 0 || block[7] !== 0 ||
        result?.telemetry?.blocks !== 1 || result?.telemetry?.postRA !== true ||
        !Number.isSafeInteger(decoded) || decoded < 1 || decoded > limit ||
        !Number.isSafeInteger(decodedBytes) || decodedBytes < 1 || decodedBytes > snapshot.length ||
        snapshot.byteLength > maxBytes || block.byteLength > maxBytes - snapshot.byteLength ||
        !canReuseLinkedGuestPC(proof, snapshot, pc, snapshot, request.config)) {
      ++rejected;
      return false;
    }
    const old = entries.get(request.key);
    if (old && canReuseLinkedGuestPC(old.proof, old.snapshot, pc, snapshot, request.config)) {
      // Identical code must not acquire inconsistent proof or extent metadata.
      if (old.proof.exitOffset !== proof.exitOffset || old.decoded !== decoded ||
          old.decodedBytes !== decodedBytes) {
        remove(request.key, old);
        ++rejected;
        return false;
      }
      touch(request.key, old);
      return true;
    }
    // Copy before eviction. Neither caller-owned input nor output is retained.
    const copy = Uint8Array.from(snapshot);
    const wasm = Uint8Array.from(block);
    const copiedProof = Object.freeze({
      entryPC: pc, exitOffset: proof.exitOffset, memoryPages: request.config.memoryPages,
      mem32Table32: request.config.mem32Table32,
      options: Object.freeze({
        tailChaining: request.config.tailChaining, multiblock: request.config.multiblock,
        hoistFastMem: request.config.hoistFastMem,
        elideStraightlineBudgetCheck: request.config.elideStraightlineBudgetCheck,
        inlineTlb: request.config.inlineTlb, branchPage: request.config.branchPage,
      }),
    });
    if (!canReuseLinkedGuestPC(copiedProof, copy, pc, copy, request.config)) {
      ++rejected;
      return false;
    }
    const cost = copy.byteLength + wasm.byteLength;
    if (old) {
      ++collisions;
      remove(request.key, old);
    }
    while (entries.size >= maxEntries || cost > maxBytes - bytes) {
      const [key, victim] = entries.entries().next().value;
      remove(key, victim);
      ++evictions;
    }
    entries.set(request.key, {snapshot: copy, block: wasm, proof: copiedProof, decoded, decodedBytes, cost});
    bytes += cost;
    ++stored;
    return true;
  }
  function clear() {
    entries.clear();
    bytes = 0;
  }
  return {lookup, remember, stats, clear};
}
