// SPDX-License-Identifier: MIT
import {sameBytes} from './same-bytes.mjs';

// The exact-byte cache is deliberately small. The byte budget limits retained
// source snapshots as well as the number of V8 Module objects kept reachable.
const HARD_MAX_ENTRIES = 2048;
const HARD_MAX_BYTES = 8 * 1024 * 1024;
const HARD_MAX_SINGLE_BYTES = 64 * 1024;

// Keys never leave this cache. Native byte order is fine, and a bucket
// match always requires an exact comparison, including the final 0–3 bytes.
function bucketKey(words, bytes, length) {
  let key = 0x811c9dc5 ^ length;
  const count = length >>> 2;
  // Break the multiply dependency chain on larger modules. These four
  // accumulators cover every word, and the scalar tail covers any remainder.
  let i = 0;
  if (count >= 8) {
    let a = key, b = 0x9e3779b9, c = 0x85ebca77, d = 0xc2b2ae3d;
    for (; i + 4 <= count; i += 4) {
      a = Math.imul(a ^ words[i], 0x01000193);
      b = Math.imul(b ^ words[i + 1], 0x01000193);
      c = Math.imul(c ^ words[i + 2], 0x01000193);
      d = Math.imul(d ^ words[i + 3], 0x01000193);
    }
    key = Math.imul(a, 0x9e3779b1) ^ b;
    key = Math.imul(key ^ c, 0x85ebca77);
    key = Math.imul(key ^ d, 0xc2b2ae3d);
  }
  for (; i < count; ++i)
    key = Math.imul(key ^ words[i], 0x01000193);
  for (let i = count * 4; i < length; ++i)
    key = Math.imul(key ^ bytes[i], 0x01000193);
  return key;
}

function matches(entry, words, bytes, length) {
  if (entry.bytes.length !== length) return false;
  const stored = entry.words;
  let i = 0;
  for (; i + 4 <= stored.length; i += 4) {
    if ((stored[i] ^ words[i]) | (stored[i + 1] ^ words[i + 1]) |
        (stored[i + 2] ^ words[i + 2]) | (stored[i + 3] ^ words[i + 3])) return false;
  }
  for (; i < stored.length; ++i)
    if (stored[i] !== words[i]) return false;
  for (let i = stored.length * 4; i < length; ++i)
    if (entry.bytes[i] !== bytes[i]) return false;
  return true;
}

function positiveLimit(value, name, hardMax) {
  if (!Number.isSafeInteger(value) || value < 1 || value > hardMax)
    throw new RangeError(`${name} must be an integer from 1 to ${hardMax}`);
  return value;
}

export function createBoundedModuleReuse({
  maxEntries = HARD_MAX_ENTRIES,
  maxBytes = HARD_MAX_BYTES,
  maxSingleBytes = HARD_MAX_SINGLE_BYTES,
} = {}) {
  maxEntries = positiveLimit(maxEntries, 'maxEntries', HARD_MAX_ENTRIES);
  maxBytes = positiveLimit(maxBytes, 'maxBytes', HARD_MAX_BYTES);
  maxSingleBytes = positiveLimit(maxSingleBytes, 'maxSingleBytes', HARD_MAX_SINGLE_BYTES);
  if (maxSingleBytes > maxBytes)
    throw new RangeError('maxSingleBytes cannot exceed maxBytes');

  // At most 4096 bucket heads. The same entry links the collision chain
  // and LRU, so a hit only rewires pointers, even under sustained churn.
  let capacity = 2;
  while (capacity < maxEntries * 2) capacity *= 2;
  const buckets = new Array(capacity).fill(null);
  const index = hash => (hash ^ (hash >>> 16)) & (capacity - 1);
  let oldest = null, newest = null;
  // Snapshot shared or unaligned input once. Scratch stays local to this
  // synchronous lookup; only misses need storage that outlives the call.
  const scratch = new Uint8Array(maxSingleBytes);
  const words = new Uint32Array(scratch.buffer, 0, maxSingleBytes >>> 2);
  const stats = {
    enabled: true,
    lookups: 0,
    hits: 0,
    misses: 0,
    constructs: 0,
    constructFailures: 0,
    admissions: 0,
    evictions: 0,
    oversized: 0,
    lookupFailures: 0,
    fullComparisons: 0,
    comparisonBytes: 0,
    entries: 0,
    bytes: 0,
    peakEntries: 0,
    peakBytes: 0,
    maxEntries,
    maxBytes,
    maxSingleBytes,
    clears: 0,
    clearedEntries: 0,
  };

  function unlink(entry) {
    if (entry.prev) entry.prev.next = entry.next;
    else oldest = entry.next;
    if (entry.next) entry.next.prev = entry.prev;
    else newest = entry.prev;
  }

  function append(entry) {
    entry.prev = newest;
    entry.next = null;
    if (newest) newest.next = entry;
    else oldest = entry;
    newest = entry;
  }

  function touch(entry) {
    if (entry === newest) return;
    unlink(entry);
    append(entry);
  }

  function lookup(input) {
    ++stats.lookups;
    if (!(input instanceof Uint8Array)) throw new TypeError('module bytes must be a Uint8Array');
    const length = input.byteLength;
    if (length > maxSingleBytes) {
      ++stats.misses;
      ++stats.oversized;
      return {cacheable: false, bytes: null};
    }

    try {
      scratch.set(input);
    } catch {
      ++stats.lookupFailures;
      ++stats.misses;
      return {cacheable: false, bytes: null};
    }
    const hash = bucketKey(words, scratch, length);
    for (let entry = buckets[index(hash)]; entry; entry = entry.chain) {
      if (entry.hash !== hash) continue;
      ++stats.fullComparisons;
      stats.comparisonBytes += length;
      if (!matches(entry, words, scratch, length)) continue;
      ++stats.hits;
      touch(entry);
      return {module: entry.module, cacheable: false, bytes: null};
    }
    ++stats.misses;
    return {hash, cacheable: true, bytes: scratch.slice(0, length)};
  }

  function construct(ticket, fallbackBytes) {
    const bytes = ticket?.bytes ?? fallbackBytes;
    if (!(bytes instanceof Uint8Array)) throw new TypeError('module bytes must be a Uint8Array');
    ++stats.constructs;
    try {
      return new WebAssembly.Module(bytes);
    } catch (error) {
      ++stats.constructFailures;
      throw error;
    }
  }

  function evictOldest() {
    const entry = oldest;
    if (!entry) return false;
    unlink(entry);
    if (entry.prior) entry.prior.chain = entry.chain;
    else buckets[index(entry.hash)] = entry.chain;
    if (entry.chain) entry.chain.prior = entry.prior;
    --stats.entries;
    stats.bytes -= entry.bytes.byteLength;
    ++stats.evictions;
    return true;
  }

  function publish(ticket, module) {
    if (!ticket?.cacheable || !ticket.bytes || !module) return false;
    const {bytes, hash} = ticket;
    if (bytes.byteLength > maxSingleBytes || bytes.byteLength > maxBytes) {
      ++stats.oversized;
      return false;
    }
    const i = index(hash);
    for (let entry = buckets[i]; entry; entry = entry.chain) {
      if (entry.hash !== hash) continue;
      ++stats.fullComparisons;
      stats.comparisonBytes += bytes.byteLength;
      if (!sameBytes(entry.bytes, bytes)) continue;
      touch(entry);
      return false;
    }
    while (stats.entries >= maxEntries || stats.bytes + bytes.byteLength > maxBytes)
      if (!evictOldest()) return false;
    // Eviction may have changed this bucket, including its head.
    const entry = {hash, bytes, module, chain: buckets[i], prior: null, prev: null, next: null,
      words: new Uint32Array(bytes.buffer, bytes.byteOffset, bytes.length >>> 2)};
    if (entry.chain) entry.chain.prior = entry;
    buckets[i] = entry;
    append(entry);
    ++stats.entries;
    stats.bytes += bytes.byteLength;
    stats.peakEntries = Math.max(stats.peakEntries, stats.entries);
    stats.peakBytes = Math.max(stats.peakBytes, stats.bytes);
    ++stats.admissions;
    return true;
  }

  function clear() {
    stats.clearedEntries += stats.entries;
    ++stats.clears;
    buckets.fill(null);
    oldest = newest = null;
    scratch.fill(0);
    stats.entries = 0;
    stats.bytes = 0;
  }

  return {
    lookup,
    construct,
    publish,
    clear,
    lookupFailed() { ++stats.lookupFailures; },
    snapshot() { return {...stats}; },
  };
}
