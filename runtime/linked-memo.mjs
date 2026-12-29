// SPDX-License-Identifier: MIT
import {sameBytes, comparisonView, sameViews} from './same-bytes.mjs';

const MAX_ENTRIES = 4096;
const MAX_PAYLOAD_BYTES = 8 * 1024 * 1024;
const MAX_SINGLE_PAGE_INPUT = 4096;
const TWO_PAGE_BRANCH_FLAG = 0x01000000;
const TWO_PAGE_BYTES = 4096;
const PAGE_SIZE = 4096;
const MEMORY_PAGE_SIZE = 65536;
const MAX_GUEST_PC = 1n << 47n;
const BRANCH_HINT_BUCKETS = 4096;
const ADAPTIVE_EVIDENCE_STEP = 256;
const ADAPTIVE_HISTORY_KEYS = 65536;
const ADAPTIVE_MAX_LEVEL = 4;

// A conservative filter: collisions may cause a lookup, but cannot hide a
// hint. Fold all guest PC bits into the bucket so aligned PCs also distribute.
function branchHintBucket(pc) {
  const n = Number(pc);
  const folded = n ^ (n / 0x100000000);
  return (folded ^ (folded >>> 12) ^ (folded >>> 24)) & (BRANCH_HINT_BUCKETS - 1);
}

function unsignedInteger(value) {
  if (typeof value === 'bigint') {
    if (value < 0n || value > 0xffffffffn) return null;
    return Number(value);
  }
  return Number.isSafeInteger(value) && value >= 0 && value <= 0xffffffff ? value : null;
}

function unsignedFlags(value) {
  if (typeof value === 'bigint') {
    if (value < 0n || value > 0xffffffffn) return null;
    return Number(value);
  }
  if (!Number.isSafeInteger(value) || value < -0x80000000 || value > 0xffffffff) return null;
  return value >>> 0;
}

function guestPc(value) {
  if (typeof value === 'bigint') return value >= 0n && value < MAX_GUEST_PC ? value : null;
  if (!Number.isSafeInteger(value) || value < 0) return null;
  const pc = BigInt(value);
  return pc < MAX_GUEST_PC ? pc : null;
}

function returnedLength(status) {
  if (typeof status === 'bigint') {
    if (status < 0n || status > BigInt(Number.MAX_SAFE_INTEGER)) return null;
    return Number(status);
  }
  return Number.isSafeInteger(status) ? status : null;
}

function consumedLength(value) {
  const number = returnedLength(value);
  return number !== null && number >= 0 && number <= 0xffffffff ? number : 0;
}

function equalViewToCopy(view, copy) {
  return view.byteLength === copy.byteLength && sameBytes(view, copy);
}

function sameInput(context, entry) {
  if (entry.input.byteLength !== context.inputLength) return false;
  return entry.inputWords && context.inputWords
    ? sameViews(context.inputWords, entry.inputWords)
    : sameBytes(context.input, entry.input);
}

// A single-page entry is keyed by PC; a two-page entry by PC and staged-page
// base. Hits compare current guest bytes; owned input copies are made before
// compilation can overwrite an aliased source region.
export function createLinkedMemo(imports, getMemory, {
  twoPage = false,
  branchHints = false,
  expanded = false,
  largeWorkingSet = false,
  adaptiveWorkingSet = false,
  protectHits = false,
  shortBlocks = false,
  singleStepExactBytes = false,
  trackMissBreakdown = false,
  maxTrackedPcs = 65536,
} = {}) {
  if (!imports || typeof imports.compile_snapshot !== 'function') {
    throw new TypeError('createLinkedMemo requires compile_snapshot');
  }
  if (typeof getMemory !== 'function') throw new TypeError('createLinkedMemo requires getMemory');
  if (typeof twoPage !== 'boolean') throw new TypeError('twoPage must be a boolean');
  if (typeof branchHints !== 'boolean') throw new TypeError('branchHints must be a boolean');
  if (branchHints && !twoPage) throw new TypeError('branchHints requires twoPage:true');
  if (typeof expanded !== 'boolean') throw new TypeError('expanded must be a boolean');
  if (typeof largeWorkingSet !== 'boolean') throw new TypeError('largeWorkingSet must be a boolean');
  if (typeof adaptiveWorkingSet !== 'boolean') throw new TypeError('adaptiveWorkingSet must be a boolean');
  if (typeof protectHits !== 'boolean') throw new TypeError('protectHits must be a boolean');
  if (adaptiveWorkingSet && (!expanded || largeWorkingSet))
    throw new RangeError('adaptiveWorkingSet requires expanded:true and largeWorkingSet:false');
  if (typeof shortBlocks !== 'boolean') throw new TypeError('shortBlocks must be a boolean');
  if (typeof singleStepExactBytes !== 'boolean')
    throw new TypeError('singleStepExactBytes must be a boolean');
  if (typeof trackMissBreakdown !== 'boolean')
    throw new TypeError('trackMissBreakdown must be a boolean');
  if (!Number.isSafeInteger(maxTrackedPcs) || maxTrackedPcs < 1 || maxTrackedPcs > 1048576)
    throw new RangeError('maxTrackedPcs must be an integer from 1 to 1048576');
  // Single-instruction snapshots remain bypassed unless their exact input
  // bytes are explicitly opted into the normal memo validation path.
  const minDecoded = shortBlocks || singleStepExactBytes ? 1 : 2;
  let shortHits = 0;
  const useLargeWorkingSet = expanded && largeWorkingSet;
  const initialMaxEntries = useLargeWorkingSet ? 32768 : expanded ? 16384 : MAX_ENTRIES;
  const initialMaxPayloadBytes = useLargeWorkingSet ? 64 * 1024 * 1024 :
    expanded ? 32 * 1024 * 1024 : MAX_PAYLOAD_BYTES;
  let maxEntries = initialMaxEntries, maxPayloadBytes = initialMaxPayloadBytes;
  let adaptiveLevel = 0, adaptiveEvidence = 0, adaptiveGrowths = 0;

  const compileSinglePage = imports.compile_snapshot;
  const compileTwoPageOriginal = imports.compile_snapshot_2page;
  if (twoPage && typeof compileTwoPageOriginal !== 'function') {
    throw new TypeError('twoPage memoization requires compile_snapshot_2page');
  }
  const takeConsumedBytes = imports.take_consumed_bytes;
  const getRequestedBranchPage = imports.get_requested_branch_page;
  if (branchHints && typeof getRequestedBranchPage !== 'function') {
    throw new TypeError('branchHints requires get_requested_branch_page');
  }
  const entries = new Map();
  // Counts, rather than bits, keep colliding hints valid across eviction and
  // replacement. The entry limit is at most 32768, so uint16 cannot overflow.
  let branchHintBuckets = null;
  // The dispatcher stages many requests at the same offsets. Reuse only
  // the views, never their contents. A new memory buffer needs new views
  // even when growth left the previous shared buffer attached.
  let inputView = null;
  let inputWords = null;
  let outputView = null;
  let countView = null;
  function stagedInput(buffer, ptr, length) {
    if (inputView && inputView.buffer !== buffer) outputView = countView = null;
    if (!inputView || inputView.buffer !== buffer ||
        inputView.byteOffset !== ptr || inputView.byteLength !== length) {
      const next = new Uint8Array(buffer, ptr, length);
      inputWords = comparisonView(next);
      inputView = next;
    }
    return inputView;
  }
  let lruHead = null;
  let lruTail = null;
  // The global LRU remains authoritative. These lists additionally track
  // probationary and protected entries when hit protection is enabled.
  let probationHead = null, probationTail = null;
  let protectedHead = null, protectedTail = null;
  let protectedEntries = 0, protectedBytes = 0, unhitEntries = 0;
  let promotions = 0, demotions = 0;
  let payloadBytes = 0;
  // A branch target often has many incoming edges. Index one immutable copy
  // per base, local to this memo. Older contents stay charged to their owners
  // until the last such block is removed. Never retain a guest memory view.
  const targetPages = twoPage ? new Map() : null;
  let ownedPages = 0;
  // Index only the most recently retained first span per PC. Older spans
  // remain charged to their owners until the last reference is removed.
  // Ordinary single-page entries keep their existing storage and hit path.
  const sharedInputs = branchHints ? new Map() : null;
  let sharedInputBytes = 0;
  let cacheGeneration = 0;
  let hits = 0;
  let misses = 0;
  let bypasses = 0;
  let twoPageHits = 0;
  let twoPageMisses = 0;
  let twoPageBypasses = 0;
  let twoPageEntryCount = 0;
  let branchHintHits = 0;
  let branchHintMisses = 0;
  let branchHintBypasses = 0;
  let branchHintEntryCount = 0;
  // These JIT miss counters exclude status-5 branch-page requests. A miss is
  // classified after the compiler returns so control requests don't pollute
  // the regular compiled-module statistics.
  let jitMissKeyAbsent = 0;
  let jitMissInputChanged = 0;
  let jitMissContextChanged = 0;
  let jitMissTwoPageContentChanged = 0;
  let jitMissOutputCapacity = 0;
  let jitMissOutputUnavailable = 0;
  let jitMissAfterEviction = 0;
  let evictedKeysSaturated = false;
  let moduleOutputs = 0;
  let branchRequests = 0;
  let capacityEvictions = 0;
  let pendingConsumedBytes = 0;
  let pendingBranchPage = 0n;
  const trackedPcs = trackMissBreakdown ? new Set() : null;
  // Track the actual single/two-page cache key, not just its PC. This is
  // diagnostic history only and has the same independent bound as trackedPcs.
  const evictedKeys = trackMissBreakdown ? new Set() : null;
  // Adaptive evidence must survive diagnostic resets, and is never collected
  // unless the adaptive policy is enabled.
  const adaptiveEvictedKeys = adaptiveWorkingSet ? new Set() : null;
  const missBreakdown = {
    uniquePcs: 0,
    uniquePcsSaturated: false,
    uniquePcMisses: 0,
    knownPcKeyMisses: 0,
    unclassifiedKeyMisses: 0,
    limitOneMisses: 0,
    limitGreaterThanOneMisses: 0,
    limitOneRequests: 0,
    limitGreaterThanOneRequests: 0,
    limitOneBypasses: 0,
    limitGreaterThanOneBypasses: 0,
    otherBypasses: 0,
    keyAbsentMisses: 0,
    inputChangedMisses: 0,
    contextChangedMisses: 0,
    twoPageContentChangedMisses: 0,
    outputCapacityMisses: 0,
    outputUnavailableMisses: 0,
  };

  function noteRequest(context) {
    if (!trackedPcs) return false;
    if (context.limit === 1) ++missBreakdown.limitOneRequests;
    else ++missBreakdown.limitGreaterThanOneRequests;
    if (trackedPcs.has(context.pc)) return false;
    if (trackedPcs.size >= maxTrackedPcs) {
      missBreakdown.uniquePcsSaturated = true;
      return null;
    }
    trackedPcs.add(context.pc);
    missBreakdown.uniquePcs = trackedPcs.size;
    return true;
  }

  function noteMiss(context, reason, firstSeenPc) {
    if (!trackedPcs) return;
    if (context.limit === 1) ++missBreakdown.limitOneMisses;
    else ++missBreakdown.limitGreaterThanOneMisses;
    if (reason === 'key') {
      ++missBreakdown.keyAbsentMisses;
      if (firstSeenPc) ++missBreakdown.uniquePcMisses;
      else if (firstSeenPc === false) ++missBreakdown.knownPcKeyMisses;
      else ++missBreakdown.unclassifiedKeyMisses;
    } else if (reason === 'input') ++missBreakdown.inputChangedMisses;
    else if (reason === 'context') ++missBreakdown.contextChangedMisses;
    else if (reason === 'page') ++missBreakdown.twoPageContentChangedMisses;
    else if (reason === 'capacity') ++missBreakdown.outputCapacityMisses;
    else if (reason === 'output') ++missBreakdown.outputUnavailableMisses;
  }

  function noteBypass(limitArg) {
    if (!trackedPcs) return;
    const limit = unsignedInteger(limitArg);
    if (limit === 1) ++missBreakdown.limitOneBypasses;
    else if (limit !== null && limit > 1) ++missBreakdown.limitGreaterThanOneBypasses;
    else ++missBreakdown.otherBypasses;
  }

  function resetMissBreakdown() {
    if (!trackedPcs) return;
    trackedPcs.clear();
    evictedKeys.clear();
    evictedKeysSaturated = false;
    jitMissAfterEviction = 0;
    Object.assign(missBreakdown, {
      uniquePcs:0, uniquePcsSaturated:false, uniquePcMisses:0, knownPcKeyMisses:0,
      unclassifiedKeyMisses:0,
      limitOneMisses:0, limitGreaterThanOneMisses:0, limitOneRequests:0,
      limitGreaterThanOneRequests:0, limitOneBypasses:0, limitGreaterThanOneBypasses:0,
      otherBypasses:0, keyAbsentMisses:0, inputChangedMisses:0,
      contextChangedMisses:0, twoPageContentChangedMisses:0, outputCapacityMisses:0,
      outputUnavailableMisses:0,
    });
  }

  function clearPending() {
    pendingConsumedBytes = 0;
    pendingBranchPage = 0n;
  }

  function captureAfterCall(status) {
    pendingBranchPage = typeof getRequestedBranchPage === 'function'
      ? Reflect.apply(getRequestedBranchPage, imports, [])
      : 0n;
    const length = returnedLength(status);
    // This hook runs only on real compiler returns, never on memo hits.
    if (length !== null && length >= 8) ++moduleOutputs;
    if (length === 5) ++branchRequests;
    // 5 requests a branch page. Negative/zero statuses and all control results
    // carry no reusable module or consumed-byte telemetry.
    if (length !== null && length >= 8 && length !== 5 && typeof takeConsumedBytes === 'function') {
      pendingConsumedBytes = consumedLength(Reflect.apply(takeConsumedBytes, imports, []));
    }
  }

  function requestContext(pcArg, inputPtrArg, inputLengthArg, countPtrArg, outputPtrArg,
                          capacityArg, limitArg, allowHintOnly = false) {
    const pc = guestPc(pcArg);
    const inputPtr = unsignedInteger(inputPtrArg);
    const inputLength = unsignedInteger(inputLengthArg);
    const countPtr = unsignedInteger(countPtrArg);
    const outputPtr = unsignedInteger(outputPtrArg);
    const capacity = unsignedInteger(capacityArg);
    const limit = unsignedInteger(limitArg);
    // Branch hints return only a page number and need no output or count.
    const hintOnly = countPtr === null || outputPtr === null || capacity === null;
    if (pc === null || inputPtr === null || inputLength === null || limit === null || limit === 0 ||
        (hintOnly && (!allowHintOnly || limit === 1)) ||
        (limit === 1 && !singleStepExactBytes) ||
        inputLength === 0 || inputLength > MAX_SINGLE_PAGE_INPUT ||
        inputLength > PAGE_SIZE - Number(pc & 4095n)) return null;

    const memory = getMemory();
    const buffer = memory?.buffer;
    if (!buffer) return null;
    const memoryBytes = buffer.byteLength;
    if (memoryBytes <= 0 || memoryBytes % MEMORY_PAGE_SIZE !== 0) return null;
    let input;
    try {
      input = stagedInput(buffer, inputPtr, inputLength);
    } catch {
      return null;
    }
    return {
      memory,
      buffer,
      hintOnly,
      pc,
      input,
      inputWords,
      inputLength,
      countPtr,
      outputPtr,
      capacity,
      limit,
      pages: memoryBytes / MEMORY_PAGE_SIZE,
    };
  }

  function requestTwoPageContext(args) {
    const [pcArg, inputPtrArg, inputLengthArg, pageBaseArg, pagePtrArg, pageLengthArg,
      countPtrArg, outputPtrArg, capacityArg, limitArg, flagsArg] = args;
    const flags = unsignedFlags(flagsArg);
    if (flags === null || (flags & TWO_PAGE_BRANCH_FLAG) === 0) return null;

    const context = requestContext(pcArg, inputPtrArg, inputLengthArg, countPtrArg,
      outputPtrArg, capacityArg, limitArg);
    const pageBase = guestPc(pageBaseArg);
    const pagePtr = unsignedInteger(pagePtrArg);
    const pageLength = unsignedInteger(pageLengthArg);
    if (!context || pageBase === null || pageBase === 0n || (pageBase & 4095n) !== 0n ||
        pagePtr === null || pageLength !== TWO_PAGE_BYTES) return null;

    let page;
    try {
      page = new Uint8Array(context.buffer, pagePtr, pageLength);
    } catch {
      return null;
    }
    return {...context, pageBase, pagePtr, pageLength, flags, page};
  }

  function unlinkSegment(entry) {
    const head = entry.protected ? protectedHead : probationHead;
    const tail = entry.protected ? protectedTail : probationTail;
    const nextHead = entry.segmentPrev ? head : entry.segmentNext;
    const nextTail = entry.segmentNext ? tail : entry.segmentPrev;
    if (entry.segmentPrev) entry.segmentPrev.segmentNext = entry.segmentNext;
    if (entry.segmentNext) entry.segmentNext.segmentPrev = entry.segmentPrev;
    if (entry.protected) {
      protectedHead = nextHead;
      protectedTail = nextTail;
      --protectedEntries;
      protectedBytes -= entry.protectionBytes;
    } else {
      probationHead = nextHead;
      probationTail = nextTail;
    }
    entry.segmentPrev = entry.segmentNext = null;
  }

  function appendSegment(entry, protect) {
    entry.protected = protect;
    entry.segmentPrev = protect ? protectedTail : probationTail;
    entry.segmentNext = null;
    if (entry.segmentPrev) entry.segmentPrev.segmentNext = entry;
    if (protect) {
      if (!protectedHead) protectedHead = entry;
      protectedTail = entry;
      ++protectedEntries;
      protectedBytes += entry.protectionBytes;
    } else {
      if (!probationHead) probationHead = entry;
      probationTail = entry;
    }
  }

  function protectHit(entry) {
    if (!entry.hasHit) {
      entry.hasHit = true;
      --unhitEntries;
    }
    // Charge shared input and target bytes to every owner here. The bound
    // stays valid when other owners are removed or replaced.
    const byteLimit = Math.floor(maxPayloadBytes / 2);
    if (!entry.protected && entry.protectionBytes > byteLimit) return;
    if (entry.protected && entry === protectedTail) return;
    const wasProtected = entry.protected;
    unlinkSegment(entry);
    appendSegment(entry, true);
    if (!wasProtected) ++promotions;
    while (protectedEntries > Math.floor(maxEntries / 2) || protectedBytes > byteLimit) {
      const oldest = protectedHead;
      unlinkSegment(oldest);
      appendSegment(oldest, false);
      ++demotions;
    }
  }

  function touch(entry) {
    if (entry !== lruTail) {
      if (entry.prev) entry.prev.next = entry.next;
      else lruHead = entry.next;
      if (entry.next) entry.next.prev = entry.prev;
      entry.prev = lruTail;
      entry.next = null;
      if (lruTail) lruTail.next = entry;
      else lruHead = entry;
      lruTail = entry;
    }
    if (protectHits) protectHit(entry);
  }

  function retainInput(context, bytes) {
    const current = sharedInputs.get(context.pc);
    if (current && current.limit === context.limit && current.pages === context.pages &&
        equalViewToCopy(bytes, current.bytes)) {
      ++current.refs;
      sharedInputBytes += current.bytes.byteLength;
      return current;
    }
    const slot = {
      pc:context.pc, limit:context.limit, pages:context.pages,
      bytes, words:comparisonView(bytes), refs:1,
    };
    sharedInputs.set(context.pc, slot);
    payloadBytes += bytes.byteLength;
    return slot;
  }

  function releaseInput(slot) {
    if (slot.refs > 1) sharedInputBytes -= slot.bytes.byteLength;
    if (--slot.refs !== 0) return;
    // A newer span may already be indexed at this PC.
    if (sharedInputs.get(slot.pc) === slot) sharedInputs.delete(slot.pc);
    payloadBytes -= slot.bytes.byteLength;
  }

  function snapshotTarget(context) {
    const slot = targetPages.get(context.pageBase);
    if (slot && equalViewToCopy(context.page, slot.bytes)) return slot;
    return {bytes:context.page.slice(), refs:0, generation:cacheGeneration};
  }

  function releaseTarget(base, slot) {
    if (--slot.refs !== 0) return;
    if (targetPages.get(base) === slot) targetPages.delete(base);
    payloadBytes -= slot.bytes.byteLength;
    --ownedPages;
  }

  function removeEntry(key) {
    const entry = entries.get(key);
    if (!entry) return;
    entries.delete(key);
    if (protectHits) {
      if (!entry.hasHit) --unhitEntries;
      unlinkSegment(entry);
    }
    if (entry.prev) entry.prev.next = entry.next;
    else lruHead = entry.next;
    if (entry.next) entry.next.prev = entry.prev;
    else lruTail = entry.prev;
    entry.prev = null;
    entry.next = null;
    payloadBytes -= entry.payloadBytes;
    if (entry.inputSlot) releaseInput(entry.inputSlot);
    if (entry.kind === 'two-page') {
      --twoPageEntryCount;
      releaseTarget(entry.pageBase, entry.target);
    }
    if (entry.kind === 'branch-hint') {
      --branchHintEntryCount;
      --branchHintBuckets[entry.hintBucket];
    }
  }

  function rememberEviction(entry) {
    if (entry.kind === 'branch-hint') return;
    if (evictedKeys) {
      evictedKeys.delete(entry.key);
      if (evictedKeys.size >= maxTrackedPcs) {
        evictedKeys.delete(evictedKeys.values().next().value);
        evictedKeysSaturated = true;
      }
      evictedKeys.add(entry.key);
    }
    if (adaptiveEvictedKeys && adaptiveLevel < ADAPTIVE_MAX_LEVEL) {
      adaptiveEvictedKeys.delete(entry.key);
      if (adaptiveEvictedKeys.size >= ADAPTIVE_HISTORY_KEYS)
        adaptiveEvictedKeys.delete(adaptiveEvictedKeys.values().next().value);
      adaptiveEvictedKeys.add(entry.key);
    }
  }

  function growWorkingSet() {
    if (++adaptiveEvidence < ADAPTIVE_EVIDENCE_STEP) return;
    adaptiveEvidence = 0;
    ++adaptiveLevel;
    ++adaptiveGrowths;
    maxEntries = 16384 + 4096 * adaptiveLevel;
    maxPayloadBytes = (32 + 8 * adaptiveLevel) * 1024 * 1024;
    if (adaptiveLevel === ADAPTIVE_MAX_LEVEL) adaptiveEvictedKeys.clear();
  }

  function evictOldest() {
    // Once every resident has been hit, use the global LRU even if some
    // entries were demoted from the protected segment.
    const entry = protectHits && unhitEntries ? (probationHead ?? lruHead) : lruHead;
    if (!entry) return false;
    rememberEviction(entry);
    removeEntry(entry.key);
    ++capacityEvictions;
    return true;
  }

  function tryHit(key, context, twoPageContext = null) {
    const activeBuffer = context.memory.buffer;
    if (activeBuffer !== context.buffer || activeBuffer.byteLength !== context.pages * MEMORY_PAGE_SIZE) {
      return 'context';
    }
    const entry = entries.get(key);
    if (!entry || entry.kind !== (twoPageContext ? 'two-page' : 'single')) {
      return 'key';
    }
    if (entry.limit !== context.limit || entry.pages !== context.pages ||
        (twoPageContext && (entry.pageBase !== twoPageContext.pageBase ||
          entry.pageLength !== twoPageContext.pageLength || entry.flags !== twoPageContext.flags))) {
      return 'context';
    }
    if (!sameInput(context, entry)) {
      return 'input';
    }
    if (entry.wasm.byteLength > context.capacity) return 'capacity';
    if (twoPageContext && !equalViewToCopy(twoPageContext.page, entry.target.bytes)) {
      return 'page';
    }

    if (context.countPtr > activeBuffer.byteLength - 4) return 'output';
    try {
      if (!outputView || outputView.buffer !== activeBuffer ||
          outputView.byteOffset !== context.outputPtr || outputView.byteLength < entry.wasm.byteLength) {
        outputView = new Uint8Array(activeBuffer, context.outputPtr, entry.wasm.byteLength);
      }
      if (!countView || countView.buffer !== activeBuffer) countView = new DataView(activeBuffer);
    } catch {
      return 'output';
    }
    outputView.set(entry.wasm);
    countView.setUint32(context.countPtr, entry.decoded, true);
    pendingConsumedBytes = entry.consumed;
    pendingBranchPage = 0n;
    touch(entry);
    ++hits;
    if (entry.decoded === 1) ++shortHits;
    if (twoPageContext) ++twoPageHits;
    return entry.wasm.byteLength;
  }

  function recordJitMiss(reason, key, status, generation) {
    if (reason === 'key') ++jitMissKeyAbsent;
    else if (reason === 'input') ++jitMissInputChanged;
    else if (reason === 'context') ++jitMissContextChanged;
    else if (reason === 'page') ++jitMissTwoPageContentChanged;
    else if (reason === 'capacity') ++jitMissOutputCapacity;
    else if (reason === 'output') ++jitMissOutputUnavailable;
    // Status 5 is a page request, and other short statuses have no compiled
    // output. Count a key only once per capacity eviction, on real output.
    if (reason === 'key' && generation === cacheGeneration && returnedLength(status) >= 8) {
      if (evictedKeys?.delete(key)) ++jitMissAfterEviction;
      if (adaptiveLevel < ADAPTIVE_MAX_LEVEL && adaptiveEvictedKeys?.delete(key))
        growWorkingSet();
    }
  }

  function branchHintKey(context) {
    return `branch-hint:${context.pc.toString(16)}:${context.limit}:${context.pages}`;
  }

  function tryBranchHint(context) {
    const activeBuffer = context.memory.buffer;
    if (activeBuffer !== context.buffer || activeBuffer.byteLength !== context.pages * MEMORY_PAGE_SIZE) return false;
    const entry = entries.get(branchHintKey(context));
    if (!entry || entry.kind !== 'branch-hint' || entry.limit !== context.limit ||
        entry.pages !== context.pages ||
        !sameInput(context, entry)) return false;
    pendingConsumedBytes = 0;
    pendingBranchPage = entry.requestedPage;
    touch(entry);
    ++hits;
    if (entry.decoded === 1) ++shortHits;
    ++branchHintHits;
    return 5;
  }

  function insertEntry(key, kind, context, inputCopy, wasmBytes, decoded, consumed,
                       twoPageContext = null, target = null, requestedPage = null) {
    const shareInput = sharedInputs && (kind === 'branch-hint' || kind === 'two-page');
    const payload = (shareInput ? 0 : inputCopy.byteLength) + wasmBytes.byteLength +
      (requestedPage !== null ? 8 : 0);
    if (payload + (shareInput ? inputCopy.byteLength : 0) +
        (target?.bytes.byteLength ?? 0) > maxPayloadBytes) return;

    // Pin before replacement or eviction, which can remove the last other
    // reference. A failed compiler call never publishes or charges a slot.
    const inputSlot = shareInput ? retainInput(context, inputCopy) : null;
    // A compiler may reenter and clear the cache after snapshotTarget.
    if (target && target.generation !== cacheGeneration) {
      target.refs = 0;
      target.generation = cacheGeneration;
    }
    if (target && target.refs++ === 0) {
      targetPages.set(twoPageContext.pageBase, target);
      payloadBytes += target.bytes.byteLength;
      ++ownedPages;
    }
    removeEntry(key);
    while (entries.size >= maxEntries || payloadBytes + payload > maxPayloadBytes) {
      if (!evictOldest()) {
        if (target) releaseTarget(twoPageContext.pageBase, target);
        if (inputSlot) releaseInput(inputSlot);
        return;
      }
    }
    const entry = {
      key,
      kind,
      input: inputSlot ? inputSlot.bytes : inputCopy,
      inputWords: inputSlot ? inputSlot.words : comparisonView(inputCopy),
      wasm: wasmBytes,
      decoded,
      consumed,
      limit: context.limit,
      pages: context.pages,
      ...(inputSlot ? {inputSlot} : {}),
      ...(twoPageContext ? {
        pageBase: twoPageContext.pageBase,
        pageLength: twoPageContext.pageLength,
        flags: twoPageContext.flags,
        target,
      } : {}),
      ...(kind === 'branch-hint' ? {requestedPage, hintBucket: branchHintBucket(context.pc)} : {}),
      payloadBytes: payload,
      prev: lruTail,
      next: null,
    };
    entries.set(key, entry);
    if (kind !== 'branch-hint') evictedKeys?.delete(key);
    if (kind !== 'branch-hint') adaptiveEvictedKeys?.delete(key);
    if (lruTail) lruTail.next = entry;
    else lruHead = entry;
    lruTail = entry;
    if (protectHits) {
      entry.protectionBytes = payload + (inputSlot?.bytes.byteLength ?? 0) + (target?.bytes.byteLength ?? 0);
      entry.hasHit = false;
      ++unhitEntries;
      appendSegment(entry, false);
    }
    payloadBytes += payload;
    if (kind === 'two-page') ++twoPageEntryCount;
    if (kind === 'branch-hint') {
      ++branchHintEntryCount;
      if (!branchHintBuckets) branchHintBuckets = new Uint16Array(BRANCH_HINT_BUCKETS);
      ++branchHintBuckets[entry.hintBucket];
    }
  }

  // Keep the original zero-arity wrapper and pass through all arguments on a
  // miss. The common hit path does not need a rest array or destructuring.
  function compileSnapshot(pcArg = undefined, inputPtrArg, inputLengthArg, countPtrArg,
                           outputPtrArg, capacityArg, limitArg) {
    clearPending();
    const request = requestContext(pcArg, inputPtrArg, inputLengthArg, countPtrArg,
      outputPtrArg, capacityArg, limitArg, branchHints);
    const context = request?.hintOnly ? null : request;
    const branchContext = branchHints && request && request.limit > 1 ? request : null;
    if (branchHints) {
      if (branchContext) {
        const branchHit = branchHintEntryCount && branchHintBuckets[branchHintBucket(branchContext.pc)]
          ? tryBranchHint(branchContext) : false;
        if (branchHit !== false) return branchHit;
        ++branchHintMisses;
      } else {
        ++branchHintBypasses;
      }
    }
    let inputCopy;
    let missReason;
    let firstSeenPc = false;
    if (context) {
      firstSeenPc = noteRequest(context);
      const hit = tryHit(context.pc, context);
      if (typeof hit === 'number') return hit;
      missReason = hit;
      noteMiss(context, missReason, firstSeenPc);
      // Do this before the original import: its output region may alias input.
      inputCopy = context.input.slice();
      ++misses;
    } else {
      ++bypasses;
      noteBypass(limitArg);
    }
    const branchInputCopy = branchContext ? (inputCopy ?? branchContext.input.slice()) : null;

    const generation = cacheGeneration;
    const status = Reflect.apply(compileSinglePage, imports, arguments);
    captureAfterCall(status);
    if (context && returnedLength(status) !== 5)
      recordJitMiss(missReason, context.pc, status, generation);
    const branchInputStillCurrent = returnedLength(status) === 5 && branchContext && branchInputCopy &&
      branchContext.memory.buffer.byteLength === branchContext.pages * MEMORY_PAGE_SIZE &&
      equalViewToCopy(branchContext.input, branchInputCopy);
    if (branchHints && branchInputStillCurrent && returnedLength(status) === 5) {
      const requestedPage = guestPc(pendingBranchPage);
      if (requestedPage !== null && requestedPage > 0n && (requestedPage & 4095n) === 0n) {
        insertEntry(branchHintKey(branchContext), 'branch-hint', branchContext,
          branchInputCopy, new Uint8Array(0), 0, 0, null, null, requestedPage);
      }
    }
    if (!context) return status;

    const length = returnedLength(status);
    if (length === null || length < 8 || length === 5 || length > maxPayloadBytes ||
        length > context.capacity || pendingBranchPage !== 0n) return status;

    let decoded;
    let output;
    try {
      const buffer = context.memory.buffer;
      if (buffer.byteLength !== context.pages * MEMORY_PAGE_SIZE) return status;
      const data = new DataView(buffer);
      if (context.countPtr > buffer.byteLength - 4) return status;
      decoded = data.getUint32(context.countPtr, true);
      if (decoded < minDecoded || decoded > context.limit || pendingConsumedBytes <= 0 ||
          pendingConsumedBytes > context.inputLength) return status;
      output = new Uint8Array(buffer, context.outputPtr, length).slice();
    } catch {
      return status;
    }
    if (inputCopy.byteLength + output.byteLength > maxPayloadBytes) return status;
    insertEntry(context.pc, 'single', context, inputCopy, output, decoded, pendingConsumedBytes);
    return status;
  }

  function compileTwoPage(...args) {
    clearPending();
    if (!twoPage) {
      const status = Reflect.apply(compileTwoPageOriginal, imports, args);
      captureAfterCall(status);
      return status;
    }

    const context = requestTwoPageContext(args);
    if (!context) {
      ++bypasses;
      ++twoPageBypasses;
      noteBypass(args[9]);
      const status = Reflect.apply(compileTwoPageOriginal, imports, args);
      captureAfterCall(status);
      return status;
    }

    const key = `two-page:${context.pc.toString(16)}:${context.pageBase.toString(16)}`;
    const firstSeenPc = noteRequest(context);
    const hit = tryHit(key, context, context);
    if (typeof hit === 'number') return hit;
    const missReason = hit;
    noteMiss(context, missReason, firstSeenPc);

    // Both views can overlap the output region. Snapshot before the original
    // call stages page 2 or writes the generated module.
    const inputCopy = context.input.slice();
    const target = snapshotTarget(context);
    ++misses;
    ++twoPageMisses;
    const generation = cacheGeneration;
    const status = Reflect.apply(compileTwoPageOriginal, imports, args);
    captureAfterCall(status);
    if (returnedLength(status) !== 5) recordJitMiss(missReason, key, status, generation);
    const length = returnedLength(status);
    if (length === null || length < 8 || length === 5 || length > maxPayloadBytes ||
        length > context.capacity || pendingBranchPage !== 0n) return status;

    let decoded;
    let output;
    try {
      const buffer = context.memory.buffer;
      if (buffer.byteLength !== context.pages * MEMORY_PAGE_SIZE) return status;
      const data = new DataView(buffer);
      if (context.countPtr > buffer.byteLength - 4) return status;
      decoded = data.getUint32(context.countPtr, true);
      if (decoded < minDecoded || decoded > context.limit || pendingConsumedBytes <= 0 ||
          pendingConsumedBytes > context.inputLength) return status;
      output = new Uint8Array(buffer, context.outputPtr, length).slice();
    } catch {
      return status;
    }
    insertEntry(key, 'two-page', context, inputCopy, output, decoded, pendingConsumedBytes,
      context, target);
    return status;
  }

  const wrappedImports = {...imports, compile_snapshot: compileSnapshot};
  if (typeof compileTwoPageOriginal === 'function') wrappedImports.compile_snapshot_2page = compileTwoPage;
  if (typeof takeConsumedBytes === 'function') {
    wrappedImports.take_consumed_bytes = () => {
      const value = pendingConsumedBytes;
      pendingConsumedBytes = 0;
      return value;
    };
  }
  if (typeof getRequestedBranchPage === 'function') {
    wrappedImports.get_requested_branch_page = () => {
      const value = pendingBranchPage;
      pendingBranchPage = 0n;
      return value;
    };
  }

  const snapshot = Object.freeze({
    get shortHits() { return shortHits; },
    get shortBlocks() { return shortBlocks; },
    get moduleOutputs() { return moduleOutputs; },
    get branchRequests() { return branchRequests; },
    get entries() { return entries.size; },
    get bytes() { return payloadBytes; },
    get hits() { return hits; },
    get misses() { return misses; },
    get bypasses() { return bypasses; },
    get twoPageEnabled() { return twoPage; },
    get singleStepExactBytesEnabled() { return singleStepExactBytes; },
    get twoPageEntries() { return twoPageEntryCount; },
    get sharedPageBytes() { return (twoPageEntryCount - ownedPages) * TWO_PAGE_BYTES; },
    get sharedInputBytes() { return sharedInputBytes; },
    get twoPageHits() { return twoPageHits; },
    get twoPageMisses() { return twoPageMisses; },
    get twoPageBypasses() { return twoPageBypasses; },
    get branchHintsEnabled() { return branchHints; },
    get branchHintEntries() { return branchHintEntryCount; },
    get branchHintHits() { return branchHintHits; },
    get branchHintMisses() { return branchHintMisses; },
    get branchHintBypasses() { return branchHintBypasses; },
    get jitMissKeyAbsent() { return jitMissKeyAbsent; },
    get jitMissInputChanged() { return jitMissInputChanged; },
    get jitMissContextChanged() { return jitMissContextChanged; },
    get jitMissTwoPageContentChanged() { return jitMissTwoPageContentChanged; },
    get jitMissOutputCapacity() { return jitMissOutputCapacity; },
    get jitMissOutputUnavailable() { return jitMissOutputUnavailable; },
    get jitMissAfterEviction() { return jitMissAfterEviction; },
    get trackedEvictedKeys() { return evictedKeys?.size ?? 0; },
    get evictedKeysSaturated() { return evictedKeysSaturated; },
    get capacityEvictions() { return capacityEvictions; },
    get missBreakdownEnabled() { return trackMissBreakdown; },
    get missBreakdown() { return {...missBreakdown}; },
    get expandedEnabled() { return expanded; },
    get largeWorkingSetEnabled() { return useLargeWorkingSet; },
    get adaptiveWorkingSetEnabled() { return adaptiveWorkingSet; },
    get protectHitsEnabled() { return protectHits; },
    get protectedEntries() { return protectedEntries; },
    get protectedBytes() { return protectedBytes; },
    get promotions() { return promotions; },
    get demotions() { return demotions; },
    get adaptiveLevel() { return adaptiveLevel; },
    get adaptiveEvidence() { return adaptiveEvidence; },
    // Growths are cumulative; level and evidence reset on clear.
    get adaptiveGrowths() { return adaptiveGrowths; },
    get adaptiveTrackedEvictedKeys() { return adaptiveEvictedKeys?.size ?? 0; },
    get maxEntries() { return maxEntries; },
    get maxPayloadBytes() { return maxPayloadBytes; },
    resetMissBreakdown,
    clear() {
      entries.clear();
      targetPages?.clear();
      sharedInputs?.clear();
      evictedKeys?.clear();
      adaptiveEvictedKeys?.clear();
      adaptiveLevel = adaptiveEvidence = 0;
      maxEntries = initialMaxEntries;
      maxPayloadBytes = initialMaxPayloadBytes;
      ++cacheGeneration;
      sharedInputBytes = 0;
      ownedPages = 0;
      branchHintBuckets = null;
      inputView = inputWords = outputView = countView = null;
      lruHead = null;
      lruTail = null;
      probationHead = probationTail = protectedHead = protectedTail = null;
      protectedEntries = protectedBytes = unhitEntries = 0;
      payloadBytes = 0;
      twoPageEntryCount = 0;
      branchHintEntryCount = 0;
    },
  });
  return {imports: wrappedImports, snapshot};
}
