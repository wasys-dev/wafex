// SPDX-License-Identifier: MIT
import {sameBytes} from './same-bytes.mjs';

const SLOT_COUNT = 4096;
const MAX_STORAGE_BYTES = 8 * 1024 * 1024;
const EXPANDED_SLOT_COUNT = 16 * 1024;
const EXPANDED_MAX_STORAGE_BYTES = 16 * 1024 * 1024;
const MAX_INPUT_BYTES = 4096;
const MAX_CIR_BYTES = 16 * 1024;
const MIN_CIR3_BYTES = 40;
const MAX_U64 = (1n << 64n) - 1n;
const CIR3_MAGIC = [0x43, 0x49, 0x52, 0x33];

function isSharedBuffer(buffer) {
  if (typeof SharedArrayBuffer !== 'undefined' && buffer instanceof SharedArrayBuffer)
    return true;
  try {
    return Object.prototype.toString.call(buffer) === '[object SharedArrayBuffer]';
  } catch {
    return false;
  }
}

function isSharedView(view) {
  return isSharedBuffer(view.buffer);
}

function hasValidViewBounds(view) {
  const offset = view.byteOffset;
  const length = view.byteLength;
  const backingLength = view.buffer?.byteLength;
  return Number.isSafeInteger(offset) && offset >= 0 &&
    Number.isSafeInteger(length) && length >= 0 &&
    Number.isSafeInteger(backingLength) && backingLength >= 0 &&
    offset <= backingLength && length <= backingLength - offset;
}

function copyBytes(view) {
  const copy = new Uint8Array(view.byteLength);
  copy.set(view);
  return copy;
}

function copyInput(view) {
  return copyBytes(view);
}

function normalizeKey(pc, bytes, limit, pages) {
  if (typeof pc !== 'bigint' || pc < 0n || pc > MAX_U64) return {error:'pc'};
  if (!(bytes instanceof Uint8Array) || bytes.byteLength === 0 ||
      bytes.byteLength > MAX_INPUT_BYTES) return {error:'input_size'};
  if (!hasValidViewBounds(bytes)) return {error:'input_bounds'};
  if (isSharedView(bytes)) return {error:'shared_input'};
  if (!Number.isSafeInteger(limit) || limit <= 0) return {error:'limit'};
  if (!Number.isSafeInteger(pages) || pages <= 0) return {error:'pages'};
  return {pc, bytes, limit, pages};
}

function validateCir3(cir, pc, inputLength, limit, consumedBytes, decoded) {
  if (!(cir instanceof Uint8Array) || cir.byteLength < MIN_CIR3_BYTES ||
      cir.byteLength > MAX_CIR_BYTES) return 'cir_size';
  if (!hasValidViewBounds(cir)) return 'cir_bounds';
  if (isSharedView(cir)) return 'shared_cir';
  if (!Number.isSafeInteger(consumedBytes) || consumedBytes <= 0 ||
      consumedBytes > inputLength) return 'consumed_bytes';
  if (!Number.isSafeInteger(decoded) || decoded <= 0 || decoded > limit) return 'decoded';
  for (let i = 0; i < CIR3_MAGIC.length; ++i) {
    if (cir[i] !== CIR3_MAGIC[i]) return 'cir_magic';
  }
  const view = new DataView(cir.buffer, cir.byteOffset, cir.byteLength);
  if (view.getUint32(4, true) !== cir.byteLength || view.getBigUint64(8, true) !== pc)
    return 'cir_header';
  return null;
}

function samePending(pending, pc, bytes, limit, pages) {
  return pending && pending.pc === pc && pending.limit === limit && pending.pages === pages &&
    pending.input.byteLength === bytes.byteLength && sameBytes(pending.input, bytes);
}

function copyResult(entry) {
  try {
    return {
      cir: copyBytes(entry.cir),
      consumedBytes: entry.consumedBytes,
      decoded: entry.decoded,
    };
  } catch {
    return null;
  }
}

export function createCirMemo({expanded = false, segmented = false} = {}) {
  const useSegmented = segmented === true;
  // Segmented mode uses the same global expanded limits, never a per-segment
  // allowance. The default and expanded-only FIFO modes remain unchanged.
  const useExpandedLimits = expanded === true || useSegmented;
  const slotCount = useExpandedLimits ? EXPANDED_SLOT_COUNT : SLOT_COUNT;
  const maxStorageBytes = useExpandedLimits ? EXPANDED_MAX_STORAGE_BYTES : MAX_STORAGE_BYTES;
  const protectedLimit = Math.floor(slotCount * 3 / 4);
  const protectedBytesLimit = Math.floor(maxStorageBytes * 3 / 4);
  const PROBATION = 0, PROTECTED = 1;
  const newQueue = () => ({head:null, tail:null, count:0, bytes:0});
  const probation = newQueue();
  const protectedQueue = newQueue();
  // One recent compile snapshot per PC. A PC with a different input or budget
  // replaces its prior entry; exact requests are compared by content.
  const entries = new Map();
  const metrics = {
    lookups:0,
    hits:0,
    misses:0,
    remembers:0,
    stored:0,
    rejected:0,
    collisions:0,
    replacements:0,
    evictions:0,
    capacityEvictions:0,
    samePcByteChanges:0,
    parameterMismatches:0,
    probationHits:0,
    protectedHits:0,
    promotions:0,
    demotions:0,
    clockSteps:0,
    secondChances:0,
    entries:0,
    storageBytes:0,
    rejectionReasons:Object.create(null),
  };
  // A lookup miss captures source bytes before the original compiler call.
  // The capture is consumed by the following remember() or discarded by the
  // next lookup(), preventing compiler-side writes from changing the key.
  let pending = null;

  // Intrusive queues make insertion, removal and promotion constant time.
  // Only a protected eviction/demotion walks reference bits, and each cleared
  // bit buys at most one extra CLOCK step until the entry is touched again.
  function append(queue, entry, segment) {
    entry.segment = segment;
    entry.prev = queue.tail;
    entry.next = null;
    if (queue.tail) queue.tail.next = entry;
    else queue.head = entry;
    queue.tail = entry;
    queue.count++;
    queue.bytes += entry.payloadBytes;
  }

  function unlink(queue, entry) {
    if (entry.prev) entry.prev.next = entry.next;
    else queue.head = entry.next;
    if (entry.next) entry.next.prev = entry.prev;
    else queue.tail = entry.prev;
    entry.prev = null;
    entry.next = null;
    queue.count--;
    queue.bytes -= entry.payloadBytes;
  }

  function demoteProtected(avoid = null) {
    let entry = protectedQueue.head;
    while (entry) {
      metrics.clockSteps++;
      // A just-promoted entry is already newest in the queue. Leave it a
      // chance even when every older entry had its reference bit set.
      if (entry === avoid && protectedQueue.count > 1) {
        unlink(protectedQueue, entry);
        append(protectedQueue, entry, PROTECTED);
        entry = protectedQueue.head;
        continue;
      }
      if (!entry.referenced) {
        unlink(protectedQueue, entry);
        append(probation, entry, PROBATION);
        metrics.demotions++;
        return true;
      }
      entry.referenced = false;
      metrics.secondChances++;
      unlink(protectedQueue, entry);
      append(protectedQueue, entry, PROTECTED);
      entry = protectedQueue.head;
    }
    return false;
  }

  function touch(entry) {
    if (entry.segment === PROBATION) {
      metrics.probationHits++;
      unlink(probation, entry);
      entry.referenced = false;
      append(protectedQueue, entry, PROTECTED);
      metrics.promotions++;
      while (protectedQueue.count > protectedLimit || protectedQueue.bytes > protectedBytesLimit) {
        if (!demoteProtected(entry)) break;
      }
    } else {
      metrics.protectedHits++;
      entry.referenced = true;
    }
  }

  function reject(reason) {
    metrics.rejected++;
    metrics.rejectionReasons[reason] = (metrics.rejectionReasons[reason] ?? 0) + 1;
    return null;
  }

  function clearEntry(pc, eviction = false) {
    const entry = entries.get(pc);
    if (!entry) return false;
    if (useSegmented)
      unlink(entry.segment === PROBATION ? probation : protectedQueue, entry);
    entries.delete(pc);
    metrics.entries--;
    metrics.storageBytes -= entry.payloadBytes;
    if (eviction) {
      metrics.evictions++;
      metrics.capacityEvictions++;
    }
    return true;
  }

  function evictOldest() {
    if (useSegmented) {
      if (!probation.head && !demoteProtected()) return false;
      return clearEntry(probation.head.pc, true);
    }
    const first = entries.keys().next();
    if (first.done) return false;
    clearEntry(first.value, true);
    return true;
  }

  function makeRoom(requiredBytes) {
    while (metrics.entries >= slotCount ||
           metrics.storageBytes + requiredBytes > maxStorageBytes) {
      if (!evictOldest()) return false;
    }
    return true;
  }

  // Both lookup APIs use the same exact key check and miss capture. A miss
  // snapshots bytes before compilation; a hit leaves the caller's buffers alone.
  function findLookupEntry(pc, bytes, limit, pages) {
    metrics.lookups++;
    pending = null;
    const key = normalizeKey(pc, bytes, limit, pages);
    if (key.error) {
      metrics.misses++;
      reject('lookup_' + key.error);
      return null;
    }

    const entry = entries.get(key.pc);
    if (entry) {
      const inputMatches = entry.input.byteLength === key.bytes.byteLength &&
        sameBytes(entry.input, key.bytes);
      if (!inputMatches) {
        metrics.samePcByteChanges++;
      } else if (entry.limit !== key.limit || entry.pages !== key.pages) {
        metrics.parameterMismatches++;
      }
      if (inputMatches && entry.limit === key.limit && entry.pages === key.pages)
        return {entry, key};
    }

    metrics.misses++;
    try {
      pending = {
        pc:key.pc,
        input:copyInput(key.bytes),
        limit:key.limit,
        pages:key.pages,
      };
    } catch {
      reject('lookup_copy_failed');
    }
    return {entry:null, key};
  }

  function lookup(pc, bytes, limit, pages) {
    const found = findLookupEntry(pc, bytes, limit, pages);
    if (!found?.entry) return null;
    const result = copyResult(found.entry);
    if (!result) {
      metrics.misses++;
      return reject('lookup_copy_failed');
    }
    metrics.hits++;
    if (useSegmented) touch(found.entry);
    return result;
  }

  // Trusted synchronous consumers can return their final staging view. The
  // callback sees metadata only; cached CIR bytes are never exposed as a view.
  function lookupCopyInto(pc, bytes, limit, pages, prepareDestination) {
    if (typeof prepareDestination !== 'function') throw new TypeError('prepare callback is required');
    const found = findLookupEntry(pc, bytes, limit, pages);
    if (!found?.entry) return null;
    metrics.hits++;
    const {entry, key} = found;
    if (useSegmented) touch(entry);
    const invalidReason = validateCir3(entry.cir, entry.pc, entry.input.byteLength,
      entry.limit, entry.consumedBytes, entry.decoded);
    const metadata = {
      byteLength:entry.cir.byteLength,
      consumedBytes:entry.consumedBytes,
      decoded:entry.decoded,
      valid:invalidReason === null,
      invalidReason,
      directCopied:false,
    };
    const destination = prepareDestination(metadata);
    if (destination && typeof destination.then === 'function')
      throw new TypeError('prepare callback must be synchronous');
    if (invalidReason === null && destination instanceof Uint8Array &&
        hasValidViewBounds(destination) && destination.byteLength >= entry.cir.byteLength &&
        destination.buffer !== key.bytes.buffer && destination.buffer !== entry.cir.buffer) {
      try {
        Uint8Array.prototype.set.call(destination, entry.cir);
        metadata.directCopied = true;
      } catch {}
    }
    return metadata;
  }

  function remember(pc, bytes, limit, pages, artifact) {
    metrics.remembers++;
    const captured = pending;
    pending = null;
    const key = normalizeKey(pc, bytes, limit, pages);
    if (key.error) return reject(key.error);
    if (!artifact || typeof artifact !== 'object') return reject('artifact');
    const cir = artifact.cir;
    const consumedBytes = artifact.consumedBytes;
    const decoded = artifact.decoded;
    const invalidCir = validateCir3(cir, key.pc, key.bytes.byteLength,
      key.limit, consumedBytes, decoded);
    if (invalidCir) return reject(invalidCir);

    let inputCopy;
    if (captured && !samePending(captured, key.pc, key.bytes, key.limit, key.pages))
      return reject('remember_key_changed');
    if (captured) {
      inputCopy = captured.input;
    } else {
      try {
        inputCopy = copyInput(key.bytes);
      } catch {
        return reject('copy_failed');
      }
    }
    let cirCopy;
    try {
      cirCopy = copyBytes(cir);
    } catch {
      return reject('copy_failed');
    }

    const payloadBytes = inputCopy.byteLength + cirCopy.byteLength;
    if (payloadBytes > maxStorageBytes) return reject('storage_entry_too_large');
    const prior = entries.get(key.pc);
    if (prior) {
      metrics.replacements++;
      clearEntry(key.pc);
    }
    if (!makeRoom(payloadBytes)) return reject('storage_full');

    const entry = {
      pc:key.pc,
      input:inputCopy,
      limit:key.limit,
      pages:key.pages,
      cir:cirCopy,
      consumedBytes,
      decoded,
      payloadBytes,
    };
    entries.set(key.pc, entry);
    if (useSegmented) {
      entry.referenced = false;
      append(probation, entry, PROBATION);
    }
    metrics.entries++;
    metrics.storageBytes += payloadBytes;
    metrics.stored++;
    return copyResult(entry);
  }

  function snapshot() {
    return {
      slotCount,
      storageLimitBytes:maxStorageBytes,
      segmented:useSegmented,
      probationEntries:probation.count,
      probationBytes:probation.bytes,
      protectedEntries:protectedQueue.count,
      protectedBytes:protectedQueue.bytes,
      protectedLimitEntries:useSegmented ? protectedLimit : 0,
      protectedLimitBytes:useSegmented ? protectedBytesLimit : 0,
      probationHits:metrics.probationHits,
      protectedHits:metrics.protectedHits,
      promotions:metrics.promotions,
      demotions:metrics.demotions,
      clockSteps:metrics.clockSteps,
      secondChances:metrics.secondChances,
      storageBytes:metrics.storageBytes,
      maxInputBytes:MAX_INPUT_BYTES,
      maxCirBytes:MAX_CIR_BYTES,
      entries:metrics.entries,
      lookups:metrics.lookups,
      hits:metrics.hits,
      misses:metrics.misses,
      remembers:metrics.remembers,
      stored:metrics.stored,
      rejected:metrics.rejected,
      collisions:metrics.collisions,
      replacements:metrics.replacements,
      evictions:metrics.evictions,
      capacityEvictions:metrics.capacityEvictions,
      samePcByteChanges:metrics.samePcByteChanges,
      parameterMismatches:metrics.parameterMismatches,
      rejectionReasons:Object.fromEntries(Object.entries(metrics.rejectionReasons).sort()),
    };
  }

  function clear() {
    pending = null;
    entries.clear();
    probation.head = probation.tail = null;
    probation.count = probation.bytes = 0;
    protectedQueue.head = protectedQueue.tail = null;
    protectedQueue.count = protectedQueue.bytes = 0;
    metrics.storageBytes = 0;
    metrics.entries = 0;
  }
  return {lookup, lookupCopyInto, remember, snapshot, clear};
}
