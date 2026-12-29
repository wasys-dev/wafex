// SPDX-License-Identifier: MIT

// The exact-byte cache is deliberately small. The byte budget limits retained
// source snapshots as well as the number of V8 Module objects kept reachable.
const HARD_MAX_ENTRIES = 2048;
const HARD_MAX_BYTES = 8 * 1024 * 1024;
const HARD_MAX_SINGLE_BYTES = 64 * 1024;

// Keys never leave this cache. Native byte order is fine, and a bucket
// match always requires an exact comparison, including the final 0–3 bytes.
const SAMPLE_THRESHOLD = 256;
function bucketKey(words, bytes, length) {
  let key = 0x811c9dc5 ^ length;
  const count = length >>> 2;
  if (length <= SAMPLE_THRESHOLD) {
    for (let i = 0; i < count; ++i)
      key = Math.imul(key ^ words[i], 0x01000193);
  } else {
    // Spread probes over the body as well as the common Wasm header and tail.
    const stride = Math.floor((count - 1) / 31);
    for (let i = 0; i < 31; ++i)
      key = Math.imul(key ^ words[i * stride], 0x01000193);
    key = Math.imul(key ^ words[count - 1], 0x01000193);
  }
  for (let i = count * 4; i < length; ++i)
    key = Math.imul(key ^ bytes[i], 0x01000193);
  return key;
}

// Promote only colliding sampled keys to a full, four lane hash. Each
// candidate still requires an exact comparison before it can be reused.
function fullKey(words, bytes, length) {
  let a = 0x811c9dc5 ^ length, b = 0x9e3779b9 ^ length;
  let c = 0x85ebca6b ^ length, d = 0xc2b2ae35 ^ length;
  const count = length >>> 2;
  let i = 0;
  for (; i + 3 < count; i += 4) {
    a = Math.imul(a ^ words[i], 0x01000193);
    b = Math.imul(b ^ words[i + 1], 0x01000193);
    c = Math.imul(c ^ words[i + 2], 0x01000193);
    d = Math.imul(d ^ words[i + 3], 0x01000193);
  }
  for (; i < count; ++i) a = Math.imul(a ^ words[i], 0x01000193);
  for (let j = count * 4; j < length; ++j) d = Math.imul(d ^ bytes[j], 0x01000193);
  let h = Math.imul(a ^ b, 0x85ebca6b) ^ Math.imul(c ^ d, 0xc2b2ae35);
  h ^= h >>> 16;
  h = Math.imul(h, 0x85ebca6b);
  return h ^ (h >>> 13);
}

function matches(entry, words, bytes, length) {
  if (entry.bytes.length !== length) return false;
  const stored = entry.words;
  let i = 0;
  for (; i + 3 < stored.length; i += 4)
    if ((stored[i] ^ words[i]) | (stored[i + 1] ^ words[i + 1]) |
        (stored[i + 2] ^ words[i + 2]) | (stored[i + 3] ^ words[i + 3])) return false;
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

  function addSecondary(group, entry) {
    const hash = fullKey(entry.words, entry.bytes, entry.bytes.length);
    let entries = group.byHash.get(hash);
    if (!entries) group.byHash.set(hash, entries = new Set());
    entries.add(entry);
    entry.group = group;
    entry.secondaryHash = hash;
    if (group.offset >= 0 && group.offset < entry.words.length) {
      const word = entry.words[group.offset];
      const slot = group.byWord.get(word);
      if (!slot) group.byWord.set(word, entry);
      else if (slot instanceof Set) slot.add(entry);
      else group.byWord.set(word, new Set([slot, entry]));
    }
  }

  function promote(hash, first, words, length) {
    // Find one word that separates the first collision. Other entries can
    // share that word; ambiguous slots fall back to the full key.
    const count = Math.min(first.words.length, length >>> 2);
    let offset = 0;
    while (offset < count && first.words[offset] === words[offset]) ++offset;
    if (offset === count) offset = -1;
    const group = {byHash: new Map(), byWord: offset < 0 ? null : new Map(), offset};
    for (let entry = buckets[index(hash)]; entry; entry = entry.chain)
      if (entry.hash === hash) addSecondary(group, entry);
    return group;
  }

  function compareEntry(entry, words, bytes, length) {
    ++stats.fullComparisons;
    stats.comparisonBytes += length;
    return matches(entry, words, bytes, length);
  }

  function find(hash, words, bytes, length) {
    let group, checked = null;
    for (let entry = buckets[index(hash)]; entry; entry = entry.chain) {
      if (entry.hash !== hash) continue;
      if (entry.group) {
        group = entry.group;
        break;
      }
      if (compareEntry(entry, words, bytes, length)) return entry;
      // Short keys already hash every word. Promote a sampled collision so
      // many modules differing between probes do not form a linear scan.
      if (length > SAMPLE_THRESHOLD || entry.bytes.length > SAMPLE_THRESHOLD) {
        checked = entry;
        group = promote(hash, entry, words, length);
        break;
      }
    }
    if (!group) return null;
    if (!checked && group.offset >= 0 && group.offset < (length >>> 2)) {
      const slot = group.byWord.get(words[group.offset]);
      if (slot && !(slot instanceof Set)) {
        checked = slot;
        // A unique probe still needs the same exact comparison as a full key.
        if (compareEntry(checked, words, bytes, length)) return checked;
      }
    }
    const entries = group.byHash.get(fullKey(words, bytes, length));
    if (entries)
      for (const entry of entries)
        if (entry !== checked && compareEntry(entry, words, bytes, length)) return entry;
    return null;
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
    const entry = find(hash, words, scratch, length);
    if (entry) {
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
    if (entry.group) {
      const group = entry.group;
      const entries = group.byHash.get(entry.secondaryHash);
      entries.delete(entry);
      if (!entries.size) group.byHash.delete(entry.secondaryHash);
      if (group.offset >= 0 && group.offset < entry.words.length) {
        const word = entry.words[group.offset];
        const slot = group.byWord.get(word);
        if (slot === entry) group.byWord.delete(word);
        else {
          slot.delete(entry);
          if (slot.size === 1) group.byWord.set(word, slot.values().next().value);
        }
      }
    }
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
    const byteWords = new Uint32Array(bytes.buffer, bytes.byteOffset, bytes.length >>> 2);
    const existing = find(hash, byteWords, bytes, bytes.length);
    if (existing) {
      touch(existing);
      return false;
    }
    const i = index(hash);
    while (stats.entries >= maxEntries || stats.bytes + bytes.byteLength > maxBytes)
      if (!evictOldest()) return false;
    // Eviction may have changed this bucket, including its head.
    const entry = {hash, bytes, module, chain: buckets[i], prior: null, prev: null, next: null,
      words: byteWords, secondaryHash: null, group: null};
    for (let peer = buckets[i]; peer; peer = peer.chain) {
      if (peer.hash === hash) {
        if (peer.group) addSecondary(peer.group, entry);
        break;
      }
    }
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
