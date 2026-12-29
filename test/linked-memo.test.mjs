// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {createLinkedMemo} from '../runtime/linked-memo.mjs';

const memory = new WebAssembly.Memory({initial: 2, maximum: 4});
const INPUT = 0x100;
const COUNT = 0x300;
const OUTPUT = 0x400;
const PAGE_PTR = 0x1000;
const PAGE_BYTES = 4096;
const TWO_PAGE_BRANCH_FLAG = 0x01000000;
const MODULE = Uint8Array.from([0, 97, 115, 109, 1, 0, 0, 0, 1, 2, 3, 4]);

function mockImports(targetMemory = memory, {twoPageCompilesHint = false} = {}) {
  let compiles = 0;
  let twoPageCalls = 0;
  let lastConsumed = 0;
  let branchPage = 0n;
  const imports = {
    compile_snapshot(pc, inputPtr, inputLength, countPtr, outputPtr, capacity, limit) {
      ++compiles;
      lastConsumed = 0;
      branchPage = 0n;
      const bytes = new Uint8Array(targetMemory.buffer, inputPtr, inputLength);
      if (inputLength === 0) return 0;
      if (bytes[0] === 0xe1) return -1;
      if (bytes[0] === 0xe2) {
        branchPage = 0x9000n;
        return 5;
      }
      if (bytes[0] === 0xe3) return -5;
      if (bytes[0] === 0xe4) return 0;
      if (capacity < MODULE.byteLength) return 0;
      new Uint8Array(targetMemory.buffer, outputPtr, MODULE.byteLength).set(MODULE);
      new DataView(targetMemory.buffer).setUint32(countPtr, bytes[0] === 0xe5 ? 1 : 2, true);
      lastConsumed = bytes[0] === 0xe6 ? 0 : inputLength;
      return MODULE.byteLength;
    },
    compile_snapshot_2page(pc, inputPtr, inputLength, pageBase, pagePtr, pageLength,
                           countPtr, outputPtr, capacity, limit, flags) {
      ++twoPageCalls;
      lastConsumed = 0;
      branchPage = 0n;
      if (arguments.length !== 11) return 0;
      if (((Number(flags) >>> 0) & TWO_PAGE_BRANCH_FLAG) === 0) {
        return this.compile_snapshot(pc, inputPtr, inputLength, countPtr, outputPtr, capacity, limit);
      }
      const bytes = new Uint8Array(targetMemory.buffer, inputPtr, inputLength);
      const page = new Uint8Array(targetMemory.buffer, pagePtr, pageLength);
      if (inputLength === 0 || pageLength !== PAGE_BYTES) return 0;
      if (bytes[0] === 0xe1) return -1;
      if (bytes[0] === 0xe2 && !twoPageCompilesHint) {
        branchPage = 0x9000n;
        return 5;
      }
      if (bytes[0] === 0xe3) return -5;
      if (bytes[0] === 0xe4) return 0;
      if (capacity < MODULE.byteLength) return 0;
      new Uint8Array(targetMemory.buffer, outputPtr, MODULE.byteLength).set(MODULE);
      new DataView(targetMemory.buffer).setUint32(countPtr,
        bytes[0] === 0xe5 ? 1 : page[0] === 0xff ? 3 : 2, true);
      lastConsumed = bytes[0] === 0xe6 ? 0 : inputLength;
      return MODULE.byteLength;
    },
    take_consumed_bytes() {
      const value = lastConsumed;
      lastConsumed = 0;
      return value;
    },
    get_requested_branch_page() {
      const value = branchPage;
      branchPage = 0n;
      return value;
    },
  };
  return {imports, get compiles() { return compiles; }, get twoPageCalls() { return twoPageCalls; }};
}

function putInput(bytes, targetMemory = memory) {
  new Uint8Array(targetMemory.buffer, INPUT, bytes.length).set(bytes);
}

function compile(imports, {pc = 0x1234n, bytes = Uint8Array.from([1, 2, 3, 4]), limit = 8, capacity = 64} = {}, targetMemory = memory) {
  putInput(bytes, targetMemory);
  return imports.compile_snapshot(pc, INPUT, bytes.length, COUNT, OUTPUT, capacity, limit);
}

function compileTwoPage(imports, {
  pc = 0x2340n,
  bytes = Uint8Array.from([1, 2, 3, 4]),
  pageBase = 0x9000n,
  pageBytes = new Uint8Array(PAGE_BYTES),
  limit = 8,
  capacity = 64,
  flags = TWO_PAGE_BRANCH_FLAG,
  inputPtr = INPUT,
  pagePtr = PAGE_PTR,
  countPtr = COUNT,
  outputPtr = OUTPUT,
} = {}, targetMemory = memory) {
  new Uint8Array(targetMemory.buffer, inputPtr, bytes.length).set(bytes);
  assert.equal(pageBytes.byteLength, PAGE_BYTES);
  new Uint8Array(targetMemory.buffer, pagePtr, PAGE_BYTES).set(pageBytes);
  return imports.compile_snapshot_2page(pc, inputPtr, bytes.length, pageBase, pagePtr,
    PAGE_BYTES, countPtr, outputPtr, capacity, limit, flags);
}

const mock = mockImports();
const {imports, snapshot} = createLinkedMemo(mock.imports, () => memory);
assert.equal(snapshot.branchHintsEnabled, false);
assert.equal(snapshot.expandedEnabled, false);
assert.equal(snapshot.singleStepExactBytesEnabled, false);
assert.equal(snapshot.maxEntries, 4096);
assert.equal(snapshot.maxPayloadBytes, 8 * 1024 * 1024);

// A one-time scan evicts probationary entries before a repeatedly used set.
{
  assert.throws(() => createLinkedMemo(mock.imports, () => memory, {protectHits:1}), TypeError);
  for (const protectHits of [false, true]) {
    const m = new WebAssembly.Memory({initial:2});
    const target = mockImports(m);
    const {imports, snapshot:s} = createLinkedMemo(target.imports, () => m, {protectHits});
    const bytes = Uint8Array.of(1, 2, 3, 4);
    const request = i => compile(imports, {pc:0x1000000n + BigInt(i * 16), bytes}, m);
    for (let i = 0; i < 64; ++i) {
      assert.equal(request(i), MODULE.length);
      assert.equal(request(i), MODULE.length);
    }
    for (let i = 64; i < 5064; ++i) assert.equal(request(i), MODULE.length);
    const before = target.compiles;
    for (let i = 0; i < 64; ++i) assert.equal(request(i), MODULE.length);
    assert.equal(target.compiles - before, protectHits ? 0 : 64);
    assert.equal(s.protectHitsEnabled, protectHits);
    assert.equal(s.protectedEntries, protectHits ? 64 : 0);
    assert.equal(s.protectedBytes, protectHits ? 64 * (bytes.length + MODULE.length) : 0);
    assert.equal(s.promotions, protectHits ? 64 : 0);
    assert.equal(s.demotions, 0);
    s.clear();
    assert.equal(s.protectedEntries, 0);
    assert.equal(s.protectedBytes, 0);
  }
}

// Both the entry and byte quotas apply to protected entries, including
// shared inputs/targets; replacement must release the old segment charge.
{
  const m = new WebAssembly.Memory({initial:2});
  const target = mockImports(m, {twoPageCompilesHint:true});
  const {imports, snapshot:s} = createLinkedMemo(target.imports, () => m,
    {protectHits:true, twoPage:true, branchHints:true});
  const bytes = Uint8Array.of(0xe2, 2, 3, 4);
  const pageBytes = new Uint8Array(PAGE_BYTES);
  const request = () => compileTwoPage(imports, {bytes, pageBytes}, m);
  assert.equal(compile(imports, {pc:0x2340n, bytes}, m), 5);
  assert.equal(request(), MODULE.length);
  assert.equal(compile(imports, {pc:0x2340n, bytes}, m), 5);
  assert.equal(request(), MODULE.length);
  assert.equal(s.protectedEntries, 2);
  assert.equal(s.protectedBytes, 8 + bytes.length + MODULE.length + bytes.length + PAGE_BYTES);
  pageBytes[PAGE_BYTES - 1] = 1;
  assert.equal(request(), MODULE.length);
  assert.equal(s.protectedEntries, 1);
  assert.equal(s.protectedBytes, 8 + bytes.length);
  s.clear();
  assert.equal(s.bytes, 0);
  assert.equal(s.sharedInputBytes, 0);

  const small = Uint8Array.of(1, 2, 3, 4);
  for (let i = 0; i < 2049; ++i) {
    const pc = 0x1000000n + BigInt(i * 16);
    assert.equal(compile(imports, {pc, bytes:small}, m), MODULE.length);
    assert.equal(compile(imports, {pc, bytes:small}, m), MODULE.length);
  }
  assert.equal(s.protectedEntries, Math.floor(s.maxEntries / 2));
  assert.equal(s.demotions, 1);
  assert.ok(s.protectedBytes <= Math.floor(s.maxPayloadBytes / 2));
  s.clear();
}

// JIT miss diagnostics separate absent PCs, changed input, changed settings,
// and insufficient output capacity. Status-5 controls are excluded.
const diagnosticMemory = new WebAssembly.Memory({initial:2, maximum:4});
const diagnosticMock = mockImports(diagnosticMemory);
const {imports:diagnosticImports, snapshot:diagnosticSnapshot} =
  createLinkedMemo(diagnosticMock.imports, () => diagnosticMemory);
const diagnosticPc = 0x7100n;
const diagnosticBytes = Uint8Array.from([1, 2, 3, 4]);
assert.equal(compile(diagnosticImports, {pc:diagnosticPc, bytes:diagnosticBytes}, diagnosticMemory), MODULE.byteLength);
assert.equal(diagnosticSnapshot.jitMissKeyAbsent, 1);
assert.equal(compile(diagnosticImports, {pc:diagnosticPc, bytes:diagnosticBytes}, diagnosticMemory), MODULE.byteLength);
assert.equal(diagnosticSnapshot.jitMissKeyAbsent, 1, 'a cache hit adds no miss count');
assert.equal(compile(diagnosticImports, {
  pc:diagnosticPc, bytes:Uint8Array.from([1, 2, 3, 5]),
}, diagnosticMemory), MODULE.byteLength);
assert.equal(diagnosticSnapshot.jitMissInputChanged, 1);
assert.equal(compile(diagnosticImports, {
  pc:diagnosticPc, bytes:Uint8Array.from([1, 2, 3]),
}, diagnosticMemory), MODULE.byteLength);
assert.equal(diagnosticSnapshot.jitMissInputChanged, 2, 'input length changes use the input bucket');
assert.equal(compile(diagnosticImports, {
  pc:diagnosticPc, bytes:Uint8Array.from([1, 2, 3]), limit:9,
}, diagnosticMemory), MODULE.byteLength);
assert.equal(diagnosticSnapshot.jitMissContextChanged, 1, 'instruction limit changes use the context bucket');
diagnosticMemory.grow(1);
assert.equal(compile(diagnosticImports, {
  pc:diagnosticPc, bytes:Uint8Array.from([1, 2, 3]), limit:9,
}, diagnosticMemory), MODULE.byteLength);
assert.equal(diagnosticSnapshot.jitMissContextChanged, 2, 'memory page count changes use the context bucket');
assert.equal(compile(diagnosticImports, {
  pc:diagnosticPc, bytes:Uint8Array.from([1, 2, 3]), limit:9, capacity:8,
}, diagnosticMemory), 0);
assert.equal(diagnosticSnapshot.jitMissOutputCapacity, 1);
const absentBeforeStatus5 = diagnosticSnapshot.jitMissKeyAbsent;
assert.equal(compile(diagnosticImports, {
  pc:diagnosticPc + 4n, bytes:Uint8Array.from([0xe2, 2, 3, 4]),
}, diagnosticMemory), 5);
assert.equal(diagnosticSnapshot.jitMissKeyAbsent, absentBeforeStatus5,
  'status-5 requests do not enter ordinary JIT miss counts');

// A hit returns copied output and telemetry without invoking the compiler.
assert.equal(compile(imports), MODULE.byteLength);
assert.equal(imports.take_consumed_bytes(), 4);
assert.equal(snapshot.entries, 1);
new Uint8Array(memory.buffer, OUTPUT, MODULE.byteLength).fill(0xaa);
new DataView(memory.buffer).setUint32(COUNT, 99, true);
const alternateOutput = OUTPUT + 0x100;
const alternateCount = COUNT + 4;
new Uint8Array(memory.buffer, alternateOutput, MODULE.byteLength).fill(0xaa);
new DataView(memory.buffer).setUint32(alternateCount, 99, true);
putInput(Uint8Array.from([1, 2, 3, 4]));
assert.equal(imports.compile_snapshot(0x1234n, INPUT, 4, alternateCount, alternateOutput, 64, 8), MODULE.byteLength);
assert.equal(mock.compiles, 1);
assert.deepEqual(new Uint8Array(memory.buffer, alternateOutput, MODULE.byteLength), MODULE);
assert.equal(new DataView(memory.buffer).getUint32(alternateCount, true), 2);
assert.equal(imports.take_consumed_bytes(), 4);
assert.equal(snapshot.hits, 1);

// Exact source bytes, PC, budget, and memory page count all participate in the key.
assert.equal(compile(imports, {bytes: Uint8Array.from([1, 2, 3, 5])}), MODULE.byteLength);
// This is a miss: this lean experiment keeps one last successful snapshot per PC.
assert.equal(compile(imports, {bytes: Uint8Array.from([1, 2, 3, 4])}), MODULE.byteLength);
assert.equal(compile(imports, {pc: 0x1235n}), MODULE.byteLength);
assert.equal(compile(imports, {limit: 9}), MODULE.byteLength);
assert.equal(mock.compiles, 5);
memory.grow(1);
assert.equal(compile(imports, {bytes: Uint8Array.from([1, 2, 3, 4])}), MODULE.byteLength);
assert.equal(mock.compiles, 6);

// Preserve the original key when output aliases the source buffer.
const aliasInput = Uint8Array.from([0x40, 5, 6, 7]);
const aliasPc = 0x2222n;
putInput(aliasInput);
const beforeAlias = mock.compiles;
assert.equal(imports.compile_snapshot(aliasPc, INPUT, aliasInput.length, COUNT, INPUT, 64, 8), MODULE.byteLength);
assert.equal(mock.compiles, beforeAlias + 1);
putInput(aliasInput);
assert.equal(imports.compile_snapshot(aliasPc, INPUT, aliasInput.length, COUNT, INPUT, 64, 8), MODULE.byteLength);
assert.equal(mock.compiles, beforeAlias + 1);

// Declined and special statuses, empty/oversized input, and one-instruction
// outputs never become memo entries.
const beforeDeclines = snapshot.entries;
for (const first of [0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6]) {
  assert.equal(compile(imports, {bytes: Uint8Array.from([first, 2, 3, 4])}),
    first === 0xe1 ? -1 : first === 0xe2 ? 5 : first === 0xe3 ? -5 : first === 0xe4 ? 0 : MODULE.byteLength);
  if (first === 0xe2) assert.equal(imports.get_requested_branch_page(), 0x9000n);
  if (first !== 0xe2) assert.equal(imports.get_requested_branch_page(), 0n);
  assert.equal(imports.take_consumed_bytes(), first === 0xe5 ? 4 : 0);
}
assert.equal(compile(imports, {bytes: new Uint8Array()}), 0);
assert.equal(compile(imports, {bytes: new Uint8Array(4097)}), MODULE.byteLength);
assert.equal(compile(imports, {limit: 1}), MODULE.byteLength);
assert.equal(snapshot.entries, beforeDeclines);

// A two-page call always reaches the original import and clears stale telemetry.
assert.equal(compile(imports), MODULE.byteLength);
assert.equal(imports.compile_snapshot_2page(), 0);
assert.equal(mock.twoPageCalls, 1);
assert.equal(imports.take_consumed_bytes(), 0);
const defaultTwoPageCalls = mock.twoPageCalls;
assert.equal(compileTwoPage(imports), MODULE.byteLength);
assert.equal(compileTwoPage(imports), MODULE.byteLength);
assert.equal(mock.twoPageCalls, defaultTwoPageCalls + 2,
  'two-page memoization stays disabled by default');
assert.equal(snapshot.twoPageHits, 0);

// Staged two-page results are opt-in and keyed by both guest addresses, both
// byte sequences, flags, limit, and the current memory page count.
const twoPageMemory = new WebAssembly.Memory({initial: 2, maximum: 4});
const twoPageMock = mockImports(twoPageMemory);
const {imports:twoPageImports, snapshot:twoPageSnapshot} =
  createLinkedMemo(twoPageMock.imports, () => twoPageMemory, {twoPage:true});
const pageA = new Uint8Array(PAGE_BYTES);
pageA[0] = 0x11;
pageA[127] = 0x8a;
const twoPageArgs = {pc:0x2340n, pageBase:0x9000n, pageBytes:pageA};
assert.equal(twoPageSnapshot.twoPageEnabled, true);
assert.equal(compileTwoPage(twoPageImports, twoPageArgs, twoPageMemory), MODULE.byteLength);
assert.equal(twoPageMock.twoPageCalls, 1);
assert.equal(twoPageSnapshot.twoPageEntries, 1);
assert.equal(twoPageSnapshot.jitMissKeyAbsent, 1);
assert.deepEqual(new Uint8Array(twoPageMemory.buffer, OUTPUT, MODULE.byteLength), MODULE);
assert.equal(twoPageImports.take_consumed_bytes(), 4);
assert.equal(twoPageImports.get_requested_branch_page(), 0n);

const twoPageAltOutput = OUTPUT + 0x100;
const twoPageAltCount = COUNT + 4;
assert.equal(compileTwoPage(twoPageImports, {
  ...twoPageArgs, outputPtr:twoPageAltOutput, countPtr:twoPageAltCount,
}, twoPageMemory), MODULE.byteLength);
assert.equal(twoPageMock.twoPageCalls, 1, 'identical staged page should hit');
assert.deepEqual(new Uint8Array(twoPageMemory.buffer, twoPageAltOutput, MODULE.byteLength), MODULE);
assert.equal(new DataView(twoPageMemory.buffer).getUint32(twoPageAltCount, true), 2);
assert.equal(twoPageImports.take_consumed_bytes(), 4);
assert.equal(twoPageSnapshot.twoPageHits, 1);

assert.equal(compileTwoPage(twoPageImports, {
  ...twoPageArgs, bytes:Uint8Array.from([1, 2, 3, 5]),
}, twoPageMemory), MODULE.byteLength);
assert.equal(twoPageMock.twoPageCalls, 2, 'all input bytes participate in the key');
const pageB = pageA.slice();
pageB[127] ^= 1;
assert.equal(compileTwoPage(twoPageImports, {
  ...twoPageArgs, bytes:Uint8Array.from([1, 2, 3, 5]), pageBytes:pageB,
}, twoPageMemory), MODULE.byteLength);
assert.equal(twoPageMock.twoPageCalls, 3, 'all staged page bytes participate in the key');
assert.equal(twoPageSnapshot.jitMissTwoPageContentChanged, 1);
assert.equal(compileTwoPage(twoPageImports, {...twoPageArgs, pageBase:0xa000n}, twoPageMemory), MODULE.byteLength);
assert.equal(twoPageMock.twoPageCalls, 4, 'page base participates in the key');
assert.equal(compileTwoPage(twoPageImports, {
  ...twoPageArgs, pageBase:0xa000n, flags:TWO_PAGE_BRANCH_FLAG | 1,
}, twoPageMemory), MODULE.byteLength);
assert.equal(twoPageMock.twoPageCalls, 5, 'all flags participate in the key');
assert.equal(twoPageSnapshot.jitMissContextChanged, 1, 'staged flags use the context bucket');
assert.equal(compileTwoPage(twoPageImports, {
  ...twoPageArgs, pageBase:0xa000n, limit:9, flags:TWO_PAGE_BRANCH_FLAG | 1,
}, twoPageMemory), MODULE.byteLength);
assert.equal(twoPageMock.twoPageCalls, 6, 'instruction limit participates in the key');
twoPageMemory.grow(1);
assert.equal(compileTwoPage(twoPageImports, {
  ...twoPageArgs, pageBase:0xa000n, limit:9, flags:TWO_PAGE_BRANCH_FLAG | 1,
}, twoPageMemory), MODULE.byteLength);
assert.equal(twoPageMock.twoPageCalls, 7, 'memory page count participates in the key');

const beforeTwoPageCapacity = twoPageMock.twoPageCalls;
assert.equal(compileTwoPage(twoPageImports, {
  ...twoPageArgs, pageBase:0xa000n, limit:9, flags:TWO_PAGE_BRANCH_FLAG | 1, capacity:8,
}, twoPageMemory), 0);
assert.equal(twoPageMock.twoPageCalls, beforeTwoPageCapacity + 1,
  'a cached module larger than output capacity must reach the compiler');
assert.equal(twoPageImports.take_consumed_bytes(), 0);

// Both page staging and input can alias output. The wrapper snapshots bytes
// before the original import writes the module over those same locations.
const aliasPage = new Uint8Array(PAGE_BYTES).fill(0x5a);
const beforePageAlias = twoPageMock.twoPageCalls;
assert.equal(compileTwoPage(twoPageImports, {
  ...twoPageArgs, pc:0x2380n, pageBase:0xb000n, pageBytes:aliasPage,
  pagePtr:0x6000, outputPtr:0x6000,
}, twoPageMemory), MODULE.byteLength);
assert.equal(compileTwoPage(twoPageImports, {
  ...twoPageArgs, pc:0x2380n, pageBase:0xb000n, pageBytes:aliasPage,
  pagePtr:0x6000, outputPtr:0x6000,
}, twoPageMemory), MODULE.byteLength);
assert.equal(twoPageMock.twoPageCalls, beforePageAlias + 1, 'page/output alias remains reusable');
const aliasTwoPageInput = Uint8Array.from([9, 8, 7, 6]);
const beforeInputAlias = twoPageMock.twoPageCalls;
assert.equal(compileTwoPage(twoPageImports, {
  ...twoPageArgs, pc:0x23c0n, pageBase:0xc000n, bytes:aliasTwoPageInput,
  inputPtr:0x7000, outputPtr:0x7000,
}, twoPageMemory), MODULE.byteLength);
assert.equal(compileTwoPage(twoPageImports, {
  ...twoPageArgs, pc:0x23c0n, pageBase:0xc000n, bytes:aliasTwoPageInput,
  inputPtr:0x7000, outputPtr:0x7000,
}, twoPageMemory), MODULE.byteLength);
assert.equal(twoPageMock.twoPageCalls, beforeInputAlias + 1, 'input/output alias remains reusable');

const beforeTwoPageDecline = twoPageSnapshot.twoPageEntries;
const beforeBranchRequest = twoPageMock.twoPageCalls;
const jitMissesBeforeStatus5 = twoPageSnapshot.jitMissKeyAbsent + twoPageSnapshot.jitMissInputChanged +
  twoPageSnapshot.jitMissContextChanged + twoPageSnapshot.jitMissTwoPageContentChanged +
  twoPageSnapshot.jitMissOutputCapacity + twoPageSnapshot.jitMissOutputUnavailable;
assert.equal(compileTwoPage(twoPageImports, {
  ...twoPageArgs, pc:0x2400n, pageBase:0xd000n,
  bytes:Uint8Array.from([0xe2, 2, 3, 4]),
}, twoPageMemory), 5);
assert.equal(twoPageMock.twoPageCalls, beforeBranchRequest + 1);
assert.equal(twoPageImports.get_requested_branch_page(), 0x9000n);
assert.equal(twoPageImports.take_consumed_bytes(), 0);
assert.equal(twoPageSnapshot.twoPageEntries, beforeTwoPageDecline,
  'need-branch-page controls are never cached');
assert.equal(twoPageSnapshot.jitMissKeyAbsent + twoPageSnapshot.jitMissInputChanged +
  twoPageSnapshot.jitMissContextChanged + twoPageSnapshot.jitMissTwoPageContentChanged +
  twoPageSnapshot.jitMissOutputCapacity + twoPageSnapshot.jitMissOutputUnavailable, jitMissesBeforeStatus5,
  'two-page status-5 controls do not enter ordinary JIT miss counts');
for (const first of [0xe1, 0xe3, 0xe4, 0xe5, 0xe6]) {
  assert.equal(compileTwoPage(twoPageImports, {
    ...twoPageArgs, pc:0x2400n, pageBase:0xd000n,
    bytes:Uint8Array.from([first, 2, 3, 4]),
  }, twoPageMemory), first === 0xe1 ? -1 : first === 0xe3 ? -5 : first === 0xe4 ? 0 : MODULE.byteLength);
  assert.equal(twoPageImports.get_requested_branch_page(), 0n);
  assert.equal(twoPageImports.take_consumed_bytes(), first === 0xe5 ? 4 : 0);
  assert.equal(twoPageSnapshot.twoPageEntries, beforeTwoPageDecline,
    'errors, zero status, invalid decoded count, and empty consumed bytes are not cached');
}

const beforeFallback = twoPageMock.twoPageCalls;
const beforeFallbackSingle = twoPageMock.compiles;
assert.equal(compileTwoPage(twoPageImports, {...twoPageArgs, flags:0}, twoPageMemory), MODULE.byteLength);
assert.equal(twoPageMock.twoPageCalls, beforeFallback + 1);
assert.equal(twoPageMock.compiles, beforeFallbackSingle + 1,
  'non-staged requests preserve the original single-page fallback');
assert.equal(twoPageImports.take_consumed_bytes(), 4);
assert.equal(twoPageSnapshot.twoPageBypasses, 1);

const sharedTwoPageMemory = new WebAssembly.Memory({initial:2, maximum:4, shared:true});
const sharedTwoPageMock = mockImports(sharedTwoPageMemory);
const {imports:sharedTwoPageImports, snapshot:sharedTwoPageSnapshot} =
  createLinkedMemo(sharedTwoPageMock.imports, () => sharedTwoPageMemory, {twoPage:true});
assert.equal(compileTwoPage(sharedTwoPageImports, twoPageArgs, sharedTwoPageMemory), MODULE.byteLength);
assert.equal(compileTwoPage(sharedTwoPageImports, twoPageArgs, sharedTwoPageMemory), MODULE.byteLength);
assert.equal(sharedTwoPageMock.twoPageCalls, 1, 'shared memory page bytes compare exactly');
assert.equal(sharedTwoPageSnapshot.twoPageHits, 1);
sharedTwoPageMemory.grow(1);
assert.equal(compileTwoPage(sharedTwoPageImports, twoPageArgs, sharedTwoPageMemory), MODULE.byteLength);
assert.equal(sharedTwoPageMock.twoPageCalls, 2, 'shared memory growth invalidates old page-count keys');

// Incoming edges can share storage, never the proof that a hit is current.
{
  const m = new WebAssembly.Memory({initial:2});
  const mock = mockImports(m);
  const {imports, snapshot} = createLinkedMemo(mock.imports, () => m, {twoPage:true});
  const edge = (pc, pageBytes, extra) => compileTwoPage(imports, {pc, pageBytes, ...extra}, m);
  const a = new Uint8Array(PAGE_BYTES);
  const b = a.slice();
  b[PAGE_BYTES - 1] = 1;
  const block = 4 + MODULE.byteLength;
  assert.equal(edge(1n, a), MODULE.byteLength);
  assert.equal(edge(2n, a), MODULE.byteLength);
  assert.equal(snapshot.bytes, PAGE_BYTES + 2 * block);
  assert.equal(snapshot.sharedPageBytes, PAGE_BYTES);
  assert.equal(edge(1n, b, {capacity:8}), 0);
  assert.equal(snapshot.bytes, PAGE_BYTES + 2 * block);
  assert.equal(edge(1n, b), MODULE.byteLength);
  assert.equal(mock.twoPageCalls, 4, 'a change at the last byte forces compilation');
  assert.equal(snapshot.bytes, 2 * PAGE_BYTES + 2 * block);
  assert.equal(edge(2n, a), MODULE.byteLength);
  assert.equal(mock.twoPageCalls, 4, 'another edge retains its original private snapshot');
  assert.equal(edge(2n, b), MODULE.byteLength);
  assert.equal(edge(3n, b), MODULE.byteLength);
  assert.equal(snapshot.bytes, PAGE_BYTES + 3 * block, 'releasing old bytes preserves the new index');
  assert.equal(snapshot.sharedPageBytes, 2 * PAGE_BYTES);
  // Keep each four-byte input inside one page so every request is admitted.
  for (let i = 0; i < snapshot.maxEntries; ++i) compile(imports, {pc:BigInt(i) * 4n}, m);
  assert.equal(snapshot.twoPageEntries, 0);
  assert.equal(snapshot.bytes, snapshot.maxEntries * block);
  assert.equal(snapshot.sharedPageBytes, 0);
  assert.equal(edge(3n, b), MODULE.byteLength);
  snapshot.clear();
  assert.equal(edge(1n, b), MODULE.byteLength);
  assert.equal(snapshot.bytes, PAGE_BYTES + block);
  assert.equal(snapshot.sharedPageBytes, 0);
}

twoPageSnapshot.clear();
const budgetPage = new Uint8Array(PAGE_BYTES);
for (let i = 0; i < 2050; ++i) {
  assert.equal(compileTwoPage(twoPageImports, {
    pc:0x500000n + BigInt(i) * 4n,
    pageBase:0x10000n + BigInt(i) * BigInt(PAGE_BYTES),
    pageBytes:budgetPage,
  }, twoPageMemory), MODULE.byteLength);
}
assert.ok(twoPageSnapshot.bytes <= 8 * 1024 * 1024);
assert.ok(twoPageSnapshot.twoPageEntries < 2050, 'two-page payload participates in the shared byte budget');
assert.equal(twoPageSnapshot.entries, twoPageSnapshot.twoPageEntries);

twoPageSnapshot.clear();
const repeatedPage = new Uint8Array(PAGE_BYTES).fill(0x34);
const beforeRepeatedCalls = twoPageMock.twoPageCalls;
const beforeRepeatedHits = twoPageSnapshot.twoPageHits;
for (let i = 0; i < 15000; ++i) {
  assert.equal(compileTwoPage(twoPageImports, {
    pc:0x4440n, pageBase:0x50000n, pageBytes:repeatedPage,
  }, twoPageMemory), MODULE.byteLength);
}
assert.equal(twoPageMock.twoPageCalls, beforeRepeatedCalls + 1,
  '15,000 identical staged-page requests invoke the compiler once');
assert.equal(twoPageSnapshot.twoPageHits, beforeRepeatedHits + 14999);

// A cached block still respects the caller's current output capacity.
assert.equal(compile(imports), MODULE.byteLength);
const countBeforeSmallCapacity = mock.compiles;
assert.equal(compile(imports, {capacity: 8}), 0);
assert.equal(mock.compiles, countBeforeSmallCapacity + 1);

// Input plus output payload stays bounded independently of entry count.
for (let i = 0; i < 2050; ++i) {
  const bytes = new Uint8Array(4096);
  bytes.fill(i & 255);
  bytes[0] = 0x40;
  assert.equal(compile(imports, {pc: 0x400000n + BigInt(i) * 4096n, bytes}), MODULE.byteLength);
}
assert.ok(snapshot.bytes <= 8 * 1024 * 1024);
assert.ok(snapshot.entries < 2050);
snapshot.clear();

// Entry count stays bounded under many unique PCs.
const evictionsBeforeEntryLimit = snapshot.capacityEvictions;
for (let i = 0; i < 4097; ++i) {
  assert.equal(compile(imports, {pc: 0x10000n + BigInt(i) * 4n}), MODULE.byteLength);
}
assert.equal(snapshot.entries, 4096);
assert.ok(snapshot.bytes <= 8 * 1024 * 1024);
assert.equal(snapshot.capacityEvictions, evictionsBeforeEntryLimit + 1,
  'entry-limit insertion increments the capacity eviction counter');

// A hit refreshes true LRU order. Touch PC 0, insert one new PC, and ensure
// PC 1 is evicted while the touched PC remains reusable.
snapshot.clear();
const lruBase = 0x200000n;
for (let i = 0; i < 4096; ++i)
  assert.equal(compile(imports, {pc:lruBase + BigInt(i) * 4n}), MODULE.byteLength);
const beforeLruTouch = mock.compiles;
assert.equal(compile(imports, {pc:lruBase}), MODULE.byteLength);
assert.equal(mock.compiles, beforeLruTouch);
assert.equal(compile(imports, {pc:lruBase + 4096n * 4n}), MODULE.byteLength);
assert.equal(snapshot.entries, 4096);
const beforeLruProbe = mock.compiles;
assert.equal(compile(imports, {pc:lruBase}), MODULE.byteLength);
assert.equal(mock.compiles, beforeLruProbe, 'recently touched PC should remain in the LRU');
assert.equal(compile(imports, {pc:lruBase + 4n}), MODULE.byteLength);
assert.equal(mock.compiles, beforeLruProbe + 1, 'least recently used PC should be recompiled');

// Buffer.compare accepts shared-memory views and preserves their bounds.
const sharedMemory = new WebAssembly.Memory({initial:2, maximum:4, shared:true});
const sharedMock = mockImports(sharedMemory);
const {imports:sharedImports, snapshot:sharedSnapshot} =
  createLinkedMemo(sharedMock.imports, () => sharedMemory);
const sharedBytes = Uint8Array.from([9, 8, 7, 6]);
assert.equal(compile(sharedImports, {pc:0x3300n, bytes:sharedBytes}, sharedMemory), MODULE.byteLength);
assert.equal(compile(sharedImports, {pc:0x3300n, bytes:sharedBytes}, sharedMemory), MODULE.byteLength);
assert.equal(sharedMock.compiles, 1);
assert.equal(sharedSnapshot.hits, 1);
sharedMemory.grow(1);
assert.equal(compile(sharedImports, {pc:0x3300n, bytes:sharedBytes}, sharedMemory), MODULE.byteLength);
assert.equal(sharedMock.compiles, 2, 'shared memory page count remains part of the key');
assert.equal(sharedSnapshot.entries, 1);

// Branch hints are full-input-authorized status-5 controls. They do not
// produce a module, touch output/count buffers, or stage page bytes.
const branchMemory = new WebAssembly.Memory({initial:2, maximum:4});
const branchMock = mockImports(branchMemory);
const {imports:branchImports, snapshot:branchSnapshot} =
  createLinkedMemo(branchMock.imports, () => branchMemory, {twoPage:true, branchHints:true});
const branchHintPc = 0x4400n;
const branchHintBytes = Uint8Array.from([0xe2, 2, 3, 4]);
const pageBeforeHint = new Uint8Array(PAGE_BYTES).fill(0x6b);
new Uint8Array(branchMemory.buffer, PAGE_PTR, PAGE_BYTES).set(pageBeforeHint);
new Uint8Array(branchMemory.buffer, OUTPUT, MODULE.byteLength).fill(0xa7);
new DataView(branchMemory.buffer).setUint32(COUNT, 0x12345678, true);
assert.equal(compile(branchImports, {pc:branchHintPc, bytes:branchHintBytes}, branchMemory), 5);
assert.equal(branchMock.compiles, 1);
assert.equal(branchSnapshot.branchHintEntries, 1);
assert.equal(branchImports.take_consumed_bytes(), 0);
assert.equal(branchImports.get_requested_branch_page(), 0x9000n);
assert.equal(branchImports.get_requested_branch_page(), 0n, 'the hint is consumed once per request');
assert.deepEqual(new Uint8Array(branchMemory.buffer, OUTPUT, MODULE.byteLength),
  new Uint8Array(MODULE.byteLength).fill(0xa7));
assert.equal(new DataView(branchMemory.buffer).getUint32(COUNT, true), 0x12345678);

new Uint8Array(branchMemory.buffer, OUTPUT, MODULE.byteLength).fill(0xb8);
new DataView(branchMemory.buffer).setUint32(COUNT, 0x87654321, true);
assert.equal(compile(branchImports, {pc:branchHintPc, bytes:branchHintBytes, capacity:0}, branchMemory), 5);
assert.equal(branchMock.compiles, 1, 'an exact hint avoids the second single-page compile');
assert.equal(branchSnapshot.branchHintHits, 1);
assert.equal(branchImports.take_consumed_bytes(), 0);
assert.equal(branchImports.get_requested_branch_page(), 0x9000n);
assert.equal(branchImports.get_requested_branch_page(), 0n);
assert.deepEqual(new Uint8Array(branchMemory.buffer, OUTPUT, MODULE.byteLength),
  new Uint8Array(MODULE.byteLength).fill(0xb8));
assert.equal(new DataView(branchMemory.buffer).getUint32(COUNT, true), 0x87654321);
assert.deepEqual(new Uint8Array(branchMemory.buffer, PAGE_PTR, PAGE_BYTES), pageBeforeHint,
  'hint hits do not stage second-page bytes');

const changedBranchInput = Uint8Array.from([0xe2, 2, 3, 5]);
assert.equal(compile(branchImports, {pc:branchHintPc, bytes:changedBranchInput}, branchMemory), 5);
assert.equal(branchMock.compiles, 2, 'the entire first-page byte sequence participates');
assert.equal(compile(branchImports, {pc:branchHintPc + 4n, bytes:changedBranchInput}, branchMemory), 5);
assert.equal(branchMock.compiles, 3, 'PC participates in the hint key');
assert.equal(compile(branchImports, {pc:branchHintPc + 4n, bytes:changedBranchInput, limit:9}, branchMemory), 5);
assert.equal(branchMock.compiles, 4, 'instruction limit participates in the hint key');
branchMemory.grow(1);
assert.equal(compile(branchImports, {pc:branchHintPc, bytes:changedBranchInput}, branchMemory), 5);
assert.equal(branchMock.compiles, 5, 'memory page count participates in the hint key');

// The existing two-page cache remains active and rechecks current page bytes.
const branchStageArgs = {
  pc:0x4300n, bytes:Uint8Array.from([1, 2, 3, 4]), pageBase:0xa000n,
  pageBytes:new Uint8Array(PAGE_BYTES).fill(0x31),
};
assert.equal(compileTwoPage(branchImports, branchStageArgs, branchMemory), MODULE.byteLength);
assert.equal(compileTwoPage(branchImports, branchStageArgs, branchMemory), MODULE.byteLength);
assert.equal(branchMock.twoPageCalls, 1, 'branchHints preserves two-page module hits');
assert.equal(branchSnapshot.twoPageHits, 1);
const branchStageChanged = branchStageArgs.pageBytes.slice();
branchStageChanged[117] ^= 1;
assert.equal(compileTwoPage(branchImports, {...branchStageArgs, pageBytes:branchStageChanged}, branchMemory), MODULE.byteLength);
assert.equal(branchMock.twoPageCalls, 2, 'staged-page bytes are revalidated on each two-page hit');

// A matching branch hint does not answer either staged or declined retries;
// both continue through compile_snapshot_2page and its normal staging checks.
const branchPageRetry = {pc:branchHintPc, bytes:branchHintBytes, pageBase:0x9000n,
  pageBytes:new Uint8Array(PAGE_BYTES).fill(0x4d)};
const beforeBranchRetry = branchMock.twoPageCalls;
assert.equal(compileTwoPage(branchImports, branchPageRetry, branchMemory), 5);
assert.equal(branchMock.twoPageCalls, beforeBranchRetry + 1);
assert.equal(branchImports.get_requested_branch_page(), 0x9000n);
const beforeBranchDecline = branchMock.twoPageCalls;
const beforeBranchFallbackSingle = branchMock.compiles;
assert.equal(compileTwoPage(branchImports, {...branchPageRetry, flags:0}, branchMemory), 5);
assert.equal(branchMock.twoPageCalls, beforeBranchDecline + 1);
assert.equal(branchMock.compiles, beforeBranchFallbackSingle + 1,
  'declined page retries use the original fallback compiler');
assert.equal(branchSnapshot.branchHintHits, 1, 'two-page paths never consume a first-page hint');
assert.equal(branchImports.get_requested_branch_page(), 0x9000n);
assert.equal(branchImports.get_requested_branch_page(), 0n);
assert.equal(branchImports.take_consumed_bytes(), 0);

// Colliding hint-filter buckets must survive replacement and LRU eviction.
// A normal module and a hint at the same PC remain independently reusable.
{
  const hintMemory = new WebAssembly.Memory({initial:2, maximum:4});
  const mock = mockImports(hintMemory);
  const {imports, snapshot} = createLinkedMemo(mock.imports, () => hintMemory,
    {twoPage:true, branchHints:true, singleStepExactBytes:true});
  const pcA = 0x1000n, pcB = 1n; // Both fold to bucket 1.
  const hint = Uint8Array.of(0xe2, 1, 2, 3);
  const patchedHint = Uint8Array.of(0xe2, 1, 2, 4);
  const normal = Uint8Array.of(1, 2, 3, 4);
  const run = options => compile(imports, options, hintMemory);

  assert.equal(run({pc:pcA, bytes:hint}), 5);
  assert.equal(run({pc:pcB, bytes:hint}), 5);
  assert.equal(run({pc:pcA, bytes:patchedHint}), 5);
  assert.equal(snapshot.branchHintEntries, 2, 'replacement keeps both colliding hints');
  assert.equal(run({pc:pcA, bytes:normal}), MODULE.byteLength);
  const beforeHits = mock.compiles;
  assert.equal(run({pc:pcA, bytes:normal}), MODULE.byteLength);
  assert.equal(run({pc:pcA, bytes:patchedHint}), 5);
  assert.equal(mock.compiles, beforeHits, 'normal and hint entries coexist at the same PC');

  // B is oldest. Evict it while A still occupies the same filter bucket.
  for (let i = 0; i < snapshot.maxEntries - 3; ++i)
    assert.equal(run({pc:0x200000n + BigInt(i) * 4n, bytes:normal}), MODULE.byteLength);
  assert.equal(snapshot.entries, snapshot.maxEntries);
  assert.equal(run({pc:0x200000n + BigInt(snapshot.maxEntries - 3) * 4n, bytes:normal}), MODULE.byteLength);
  assert.equal(snapshot.branchHintEntries, 1);
  const beforeProbe = mock.compiles;
  assert.equal(run({pc:pcA, bytes:patchedHint}), 5);
  assert.equal(mock.compiles, beforeProbe, 'eviction does not hide the remaining colliding hint');
  assert.equal(run({pc:pcB, bytes:hint}), 5);
  assert.equal(mock.compiles, beforeProbe + 1, 'the evicted hint is recompiled');

  snapshot.clear();
  assert.equal(snapshot.branchHintEntries, 0);
  const single = Uint8Array.of(0xe5, 2, 3, 4);
  assert.equal(run({pc:pcA, bytes:single, limit:1}), MODULE.byteLength);
  assert.equal(run({pc:pcA, bytes:patchedHint}), 5);
  const beforeStep = mock.compiles;
  const bypasses = snapshot.branchHintBypasses;
  assert.equal(run({pc:pcA, bytes:single, limit:1}), MODULE.byteLength);
  assert.equal(mock.compiles, beforeStep, 'single-step hit remains reusable alongside a hint');
  assert.equal(snapshot.branchHintBypasses, bypasses + 1);
}

// A hint and a compiled two-page block can own the same exact first span.
// Admission happens after compilation, but the saved bytes precede any
// aliased output. Distinct versions, limits and memory sizes remain separate.
for (const hintFirst of [false, true]) {
  const m = new WebAssembly.Memory({initial:2, maximum:4});
  const mock = mockImports(m, {twoPageCompilesHint:true});
  const {imports, snapshot} = createLinkedMemo(mock.imports, () => m,
    {twoPage:true, branchHints:true});
  const bytes = new Uint8Array(512).fill(0x37);
  bytes[0] = 0xe2;
  const patched = bytes.slice();
  patched[patched.length - 1] ^= 1;
  const pageBytes = new Uint8Array(PAGE_BYTES).fill(0x42);
  const pc = 0x2340n;
  const hint = (input, limit = 8) => compile(imports, {pc, bytes:input, limit}, m);
  const block = (input, extra = {}) => compileTwoPage(imports,
    {pc, bytes:input, pageBytes, outputPtr:INPUT, ...extra}, m);
  if (hintFirst) {
    assert.equal(hint(bytes), 5);
    assert.equal(block(bytes), MODULE.byteLength);
  } else {
    assert.equal(block(bytes), MODULE.byteLength);
    assert.equal(hint(bytes), 5);
  }
  const combined = PAGE_BYTES + bytes.length + MODULE.byteLength + 8;
  assert.equal(snapshot.bytes, combined);
  assert.equal(snapshot.sharedInputBytes, bytes.length);
  const beforeHits = [mock.compiles, mock.twoPageCalls];
  assert.equal(hint(bytes), 5);
  assert.equal(block(bytes), MODULE.byteLength);
  assert.deepEqual([mock.compiles, mock.twoPageCalls], beforeHits);

  assert.equal(block(bytes, {capacity:8}), 0);
  const failed = patched.slice();
  failed[0] = 0xe1;
  assert.equal(hint(failed), -1);
  assert.equal(snapshot.bytes, combined, 'failed compilations do not change ownership');
  assert.equal(snapshot.sharedInputBytes, bytes.length);
  assert.equal(hint(patched), 5);
  assert.equal(snapshot.bytes, combined + bytes.length);
  assert.equal(snapshot.sharedInputBytes, 0, 'patched bytes do not share');
  assert.equal(block(patched), MODULE.byteLength);
  assert.equal(snapshot.bytes, combined);
  assert.equal(snapshot.sharedInputBytes, bytes.length, 'replacement shares the new version');

  assert.equal(hint(patched, 9), 5);
  assert.equal(snapshot.bytes, combined + bytes.length + 8, 'limits retain separate copies');
  assert.equal(block(patched, {limit:9}), MODULE.byteLength);
  assert.equal(snapshot.bytes, combined + bytes.length + 8);
  assert.equal(snapshot.sharedInputBytes, bytes.length);
  m.grow(1);
  assert.equal(hint(patched, 9), 5);
  assert.equal(snapshot.bytes, combined + 2 * (bytes.length + 8), 'memory sizes retain separate copies');
  assert.equal(block(patched, {limit:9}), MODULE.byteLength);
  assert.equal(snapshot.bytes, combined + 2 * (bytes.length + 8));
  assert.equal(snapshot.sharedInputBytes, bytes.length);
  snapshot.clear();
  assert.equal(snapshot.bytes, 0);
  assert.equal(snapshot.sharedInputBytes, 0);

  // Older spans remain valid after leaving the one-per-PC index.
  assert.equal(hint(bytes), 5);
  assert.equal(block(bytes), MODULE.byteLength);
  assert.equal(hint(patched), 5);
  assert.equal(block(bytes, {pageBase:0xa000n}), MODULE.byteLength);
  assert.equal(snapshot.sharedInputBytes, 0, 'an unindexed older span is not reused');
  const beforeOldHit = mock.twoPageCalls;
  assert.equal(block(bytes), MODULE.byteLength);
  assert.equal(mock.twoPageCalls, beforeOldHit, 'the old entry still validates and hits');
  assert.equal(block(patched), MODULE.byteLength);
  assert.equal(block(patched, {pageBase:0xb000n}), MODULE.byteLength);
  assert.equal(snapshot.sharedInputBytes, bytes.length, 'releasing an old span preserves the newer index');
  snapshot.clear();
}

// Either owner may be evicted first; the remaining owner keeps the first span
// charged until its own eviction. All other entries use the ordinary LRU.
for (const hintFirst of [false, true]) {
  const m = new WebAssembly.Memory({initial:2, maximum:4});
  const mock = mockImports(m, {twoPageCompilesHint:true});
  const {imports, snapshot} = createLinkedMemo(mock.imports, () => m,
    {twoPage:true, branchHints:true});
  const bytes = new Uint8Array(64).fill(0xe2);
  const hint = () => compile(imports, {pc:0x2340n, bytes}, m);
  const block = () => compileTwoPage(imports, {pc:0x2340n, bytes}, m);
  if (hintFirst) {
    assert.equal(hint(), 5);
    assert.equal(block(), MODULE.byteLength);
  } else {
    assert.equal(block(), MODULE.byteLength);
    assert.equal(hint(), 5);
  }
  const ordinaryBytes = 4 + MODULE.byteLength;
  const insert = i => compile(imports, {pc:0x200000n + BigInt(i) * 4n}, m);
  for (let i = 0; i < snapshot.maxEntries - 1; ++i)
    assert.equal(insert(i), MODULE.byteLength);
  assert.equal(snapshot.entries, snapshot.maxEntries);
  assert.equal(snapshot.sharedInputBytes, 0);
  const survivor = hintFirst ? PAGE_BYTES + MODULE.byteLength : 8;
  assert.equal(snapshot.bytes, bytes.length + survivor + (snapshot.maxEntries - 1) * ordinaryBytes);
  assert.equal(insert(snapshot.maxEntries - 1), MODULE.byteLength);
  assert.equal(snapshot.bytes, snapshot.maxEntries * ordinaryBytes);
  assert.equal(snapshot.twoPageEntries, 0);
  assert.equal(snapshot.branchHintEntries, 0);
  assert.equal(snapshot.sharedInputBytes, 0);
}

// Clearing from an import must detach old ownership even if a pending
// two-page compilation held a target shared with the old cache.
{
  const m = new WebAssembly.Memory({initial:2, maximum:4});
  const mock = mockImports(m, {twoPageCompilesHint:true});
  const original = mock.imports.compile_snapshot_2page;
  let memo, clearOnCall = false;
  mock.imports.compile_snapshot_2page = function(...args) {
    if (clearOnCall) {
      clearOnCall = false;
      memo.snapshot.clear();
    }
    return Reflect.apply(original, this, args);
  };
  memo = createLinkedMemo(mock.imports, () => m, {twoPage:true, branchHints:true});
  const bytes = Uint8Array.of(0xe2, 2, 3, 4);
  const pageBytes = new Uint8Array(PAGE_BYTES).fill(0x73);
  const block = pc => compileTwoPage(memo.imports, {pc, bytes, pageBytes}, m);
  assert.equal(block(0x2340n), MODULE.byteLength);
  clearOnCall = true;
  assert.equal(block(0x2344n), MODULE.byteLength);
  assert.equal(memo.snapshot.bytes, PAGE_BYTES + bytes.length + MODULE.byteLength);
  assert.equal(memo.snapshot.sharedPageBytes, 0);
  assert.equal(compile(memo.imports, {pc:0x2344n, bytes}, m), 5);
  assert.equal(memo.snapshot.sharedInputBytes, bytes.length);
  assert.equal(memo.snapshot.bytes, PAGE_BYTES + bytes.length + MODULE.byteLength + 8);
  memo.snapshot.clear();
  assert.equal(memo.snapshot.bytes, 0);
  assert.equal(memo.snapshot.sharedInputBytes, 0);
}

// Exercise the byte ceiling with distinct targets and shared first spans.
// The remaining byte count must include exactly the live owners after eviction.
{
  const m = new WebAssembly.Memory({initial:2, maximum:4});
  const mock = mockImports(m, {twoPageCompilesHint:true});
  const {imports, snapshot} = createLinkedMemo(mock.imports, () => m,
    {twoPage:true, branchHints:true});
  const bytes = new Uint8Array(2048).fill(0xe2);
  const pageBytes = new Uint8Array(PAGE_BYTES).fill(0x21);
  for (let i = 0; i < 1400; ++i) {
    const pc = 0x1000000n + BigInt(i) * 4096n;
    const pageBase = 0x8000000n + BigInt(i) * 4096n;
    assert.equal(compile(imports, {pc, bytes}, m), 5);
    assert.equal(compileTwoPage(imports, {pc, bytes, pageBase, pageBytes}, m), MODULE.byteLength);
  }
  assert.ok(snapshot.capacityEvictions > 0);
  assert.ok(snapshot.bytes <= snapshot.maxPayloadBytes);
  assert.ok(snapshot.sharedInputBytes > 0);
  const inputCopies = snapshot.twoPageEntries + snapshot.branchHintEntries -
    snapshot.sharedInputBytes / bytes.length;
  assert.equal(snapshot.bytes, snapshot.twoPageEntries * (PAGE_BYTES + MODULE.byteLength) +
    snapshot.branchHintEntries * 8 + inputCopies * bytes.length);
}

// Expanded mode raises the entry and byte ceilings for the same shared LRU,
// including branch-hint snapshots.
const expandedMemory = new WebAssembly.Memory({initial:2, maximum:4});
const expandedMock = mockImports(expandedMemory);
const {imports:expandedImports, snapshot:expandedSnapshot} = createLinkedMemo(
  expandedMock.imports, () => expandedMemory, {twoPage:true, branchHints:true, expanded:true});
assert.equal(expandedSnapshot.expandedEnabled, true);
assert.equal(expandedSnapshot.maxEntries, 16384);
assert.equal(expandedSnapshot.maxPayloadBytes, 32 * 1024 * 1024);
const longBranchHint = new Uint8Array(PAGE_BYTES).fill(0xe2);
for (let i = 0; i < 3000; ++i) {
  assert.equal(compile(expandedImports, {
    pc:0x1000000n + BigInt(i) * BigInt(PAGE_BYTES), bytes:longBranchHint,
  }, expandedMemory), 5);
}
assert.equal(expandedSnapshot.branchHintEntries, 3000);
assert.ok(expandedSnapshot.bytes > 8 * 1024 * 1024);
assert.ok(expandedSnapshot.bytes <= 32 * 1024 * 1024);

snapshot.clear();
assert.equal(snapshot.entries, 0);
assert.equal(snapshot.bytes, 0);
// Equal-sized shared memories can have entirely different backing stores.
{
  const make = () => new WebAssembly.Memory({initial:2, maximum:4, shared:true});
  let active = make();
  const old = active;
  const target = mockImports({get buffer() { return active.buffer; }});
  const memo = createLinkedMemo(target.imports, () => active, {twoPage:true, branchHints:true});
  const run = (options = {}) => compile(memo.imports, options, active);
  assert.equal(run(), MODULE.length);
  assert.equal(run(), MODULE.length);
  new Uint8Array(old.buffer).fill(0);
  active = make();
  assert.equal(run(), MODULE.length);
  assert.equal(target.compiles, 1);
  assert.deepEqual(new Uint8Array(active.buffer, OUTPUT, MODULE.length), MODULE);
  assert.equal(new DataView(active.buffer).getUint32(COUNT, true), 2);
  assert.equal(new Uint8Array(old.buffer).some(Boolean), false);
  assert.equal(run({bytes:Uint8Array.of(1, 2, 3, 9)}), MODULE.length);
  assert.equal(target.compiles, 2, 'reused view observes new input at the same address');
  assert.equal(run({bytes:Uint8Array.of(0xe2, 2, 3, 9)}), 5);
  assert.equal(memo.imports.compile_snapshot(0x1234n, INPUT, 4, -1, -1, -1, 8), 5);
  assert.equal(memo.imports.get_requested_branch_page(), 0x9000n);
  assert.equal(target.compiles, 3, 'page hints require no valid output arguments');
}

console.log('linked memo mock: PASS');

// A one-instruction trace is reusable, an explicitly requested step is not by default.
for (const shortBlocks of [false, true]) {
  const mock = mockImports();
  const {imports, snapshot} = createLinkedMemo(mock.imports, () => memory,
    {twoPage:true, branchHints:true, shortBlocks});
  const bytes = Uint8Array.of(0xe5, 2, 3, 4);
  for (let i = 0; i < 2; ++i) for (const limit of [8, 1]) {
    assert.equal(compile(imports, {bytes, limit}), MODULE.byteLength);
    assert.equal(imports.take_consumed_bytes(), bytes.length);
    assert.equal(imports.take_consumed_bytes(), 0);
    assert.equal(new DataView(memory.buffer).getUint32(COUNT, true), 1);
  }
  assert.equal(mock.compiles, 4 - Number(shortBlocks));
  assert.equal(snapshot.moduleOutputs, mock.compiles);
  assert.equal(snapshot.shortHits, Number(shortBlocks));
  const before = mock.compiles;
  assert.equal(compile(imports, {bytes, capacity:8}), 0);
  bytes[2]++;
  compile(imports, {bytes});
  compile(imports, {bytes, limit:4});
  assert.equal(mock.compiles, before + 3);
  for (let i = 0; i < 2; i++) compileTwoPage(imports, {bytes});
  assert.equal(mock.twoPageCalls, 2 - Number(shortBlocks));
  const page = new Uint8Array(PAGE_BYTES);
  page[PAGE_BYTES - 1] = 1;
  compileTwoPage(imports, {bytes, pageBytes:page});
  assert.equal(mock.twoPageCalls, 3 - Number(shortBlocks));
  assert.equal(snapshot.shortHits, 2 * Number(shortBlocks));
  const outputs = snapshot.moduleOutputs;
  assert.equal(compile(imports, {bytes:Uint8Array.of(0xe2)}), 5);
  assert.equal(snapshot.branchRequests, 1);
  assert.equal(snapshot.moduleOutputs, outputs);
  snapshot.clear();
  assert.equal(snapshot.bytes, 0);
}

// The opt-in single-step path is keyed by full PC, limit, memory context, and
// exact input bytes. A one-byte patch at the same PC must compile as a miss.
{
  const singleStepMemory = new WebAssembly.Memory({initial:2, maximum:4});
  const mock = mockImports(singleStepMemory);
  const {imports, snapshot} = createLinkedMemo(mock.imports, () => singleStepMemory,
    {singleStepExactBytes:true});
  const pc = 0x1234n;
  const bytes = Uint8Array.of(0xe5, 2, 3, 4);
  const compileSingle = () => compile(imports, {pc, bytes, limit:1}, singleStepMemory);

  assert.equal(snapshot.singleStepExactBytesEnabled, true);
  assert.equal(compileSingle(), MODULE.byteLength);
  assert.equal(mock.compiles, 1);
  assert.equal(compileSingle(), MODULE.byteLength);
  assert.equal(mock.compiles, 1, 'identical single-step bytes reuse the cached module');
  assert.equal(snapshot.hits, 1);

  bytes[3] ^= 1;
  assert.equal(compileSingle(), MODULE.byteLength);
  assert.equal(mock.compiles, 2, 'a one-byte patch at the same PC misses cleanly');
  assert.equal(snapshot.jitMissInputChanged, 1);
  assert.equal(compileSingle(), MODULE.byteLength);
  assert.equal(mock.compiles, 2, 'the patched bytes become reusable after recompilation');
  assert.equal(snapshot.hits, 2);
}

// Optional diagnostics distinguish first visits, evicted/known PC lookups,
// changed guest bytes, and the instruction-limit class without changing cache
// behavior. The per-run PC set has an explicit cap.
{
  const diagnosticMemory = new WebAssembly.Memory({initial:2, maximum:4});
  const mock = mockImports(diagnosticMemory);
  const {imports, snapshot} = createLinkedMemo(mock.imports, () => diagnosticMemory,
    {singleStepExactBytes:true, trackMissBreakdown:true, maxTrackedPcs:2});
  const first = Uint8Array.of(0xe5, 2, 3, 4);
  assert.equal(compile(imports, {pc:0x1111n, bytes:first, limit:1}, diagnosticMemory), MODULE.byteLength);
  assert.equal(compile(imports, {pc:0x1111n, bytes:first, limit:1}, diagnosticMemory), MODULE.byteLength);
  first[3] ^= 1;
  assert.equal(compile(imports, {pc:0x1111n, bytes:first, limit:1}, diagnosticMemory), MODULE.byteLength);
  assert.equal(compile(imports, {pc:0x2222n, bytes:first, limit:1}, diagnosticMemory), MODULE.byteLength);
  assert.equal(compile(imports, {pc:0x3333n, bytes:first, limit:2}, diagnosticMemory), MODULE.byteLength);
  const detail = snapshot.missBreakdown;
  assert.equal(detail.uniquePcs, 2);
  assert.equal(detail.uniquePcsSaturated, true);
  assert.equal(detail.uniquePcMisses, 2);
  assert.equal(detail.inputChangedMisses, 1, JSON.stringify(detail));
  assert.equal(detail.limitOneMisses, 3);
  assert.equal(detail.limitGreaterThanOneMisses, 1);
  assert.equal(detail.limitOneRequests, 4);
  assert.equal(detail.limitGreaterThanOneRequests, 1);
  snapshot.resetMissBreakdown();
  assert.deepEqual(snapshot.missBreakdown, {
    uniquePcs:0, uniquePcsSaturated:false, uniquePcMisses:0, knownPcKeyMisses:0,
    unclassifiedKeyMisses:0,
    limitOneMisses:0, limitGreaterThanOneMisses:0, limitOneRequests:0,
    limitGreaterThanOneRequests:0, limitOneBypasses:0, limitGreaterThanOneBypasses:0,
    otherBypasses:0, keyAbsentMisses:0, inputChangedMisses:0,
    contextChangedMisses:0, twoPageContentChangedMisses:0, outputCapacityMisses:0,
    outputUnavailableMisses:0,
  });
  assert.equal(snapshot.missBreakdownEnabled, true);
}

// Larger ceilings require both opt-ins; the snapshot reports effective limits.
{
  const m = new WebAssembly.Memory({initial:2});
  const mock = mockImports(m);
  for (const [options, entries, bytes, enabled] of [
    [{largeWorkingSet:true}, 4096, 8, false],
    [{expanded:true}, 16384, 32, false],
    [{expanded:true, largeWorkingSet:true}, 32768, 64, true],
  ]) {
    const {snapshot:s} = createLinkedMemo(mock.imports, () => m, options);
    assert.equal(s.maxEntries, entries);
    assert.equal(s.maxPayloadBytes, bytes * 1024 * 1024);
    assert.equal(s.largeWorkingSetEnabled, enabled);
  }
  const memo = createLinkedMemo(mock.imports, () => m, {expanded:true, largeWorkingSet:true});
  const bytes = Uint8Array.of(1, 2, 3, 4);
  for (let i = 0; i < 16385; ++i)
    assert.equal(compile(memo.imports, {pc:0x1000000n + BigInt(i * 16), bytes}, m), MODULE.length);
  assert.equal(memo.snapshot.entries, 16385);
  assert.equal(memo.snapshot.capacityEvictions, 0);
  memo.snapshot.clear();
}

// Capacity history is bounded, counts real output once per evicted key, and
// ignores control results. Clearing drops the history; resetting diagnostics
// also resets the accumulated counter.
{
  const m = new WebAssembly.Memory({initial:2});
  const mock = mockImports(m);
  const memo = createLinkedMemo(mock.imports, () => m,
    {trackMissBreakdown:true, maxTrackedPcs:2});
  const bytes = Uint8Array.of(1, 2, 3, 4);
  const pc = i => 0x1000000n + BigInt(i * 16);
  const request = i => compile(memo.imports, {pc:pc(i), bytes}, m);
  for (let i = 0; i < 4099; ++i) request(i);
  assert.equal(memo.snapshot.trackedEvictedKeys, 2);
  assert.equal(memo.snapshot.evictedKeysSaturated, true);
  request(0); // Its diagnostic history was dropped.
  assert.equal(memo.snapshot.jitMissAfterEviction, 0);
  assert.equal(compile(memo.imports, {pc:pc(2), bytes:Uint8Array.of(0xe2, 2, 3, 4)}, m), 5);
  assert.equal(memo.snapshot.jitMissAfterEviction, 0);
  request(2);
  assert.equal(memo.snapshot.jitMissAfterEviction, 1);
  request(2);
  assert.equal(memo.snapshot.jitMissAfterEviction, 1);
  memo.snapshot.clear();
  assert.equal(memo.snapshot.trackedEvictedKeys, 0);
  memo.snapshot.resetMissBreakdown();
  assert.equal(memo.snapshot.jitMissAfterEviction, 0);
  assert.equal(memo.snapshot.evictedKeysSaturated, false);
}

// Two-page keys include the target page; the same PC with a different page
// is not evidence of reusing an evicted key. Branch hints are not JIT keys.
{
  const m = new WebAssembly.Memory({initial:2});
  const mock = mockImports(m);
  const memo = createLinkedMemo(mock.imports, () => m,
    {twoPage:true, branchHints:true, trackMissBreakdown:true});
  const bytes = Uint8Array.of(1, 2, 3, 4);
  const pageBytes = new Uint8Array(PAGE_BYTES);
  const pc = 0x2340n;
  const page = pageBase => compileTwoPage(memo.imports, {pc, bytes, pageBase, pageBytes}, m);
  page(0x9000n);
  page(0xa000n);
  for (let i = 0; i < 4095; ++i)
    compile(memo.imports, {pc:0x1000000n + BigInt(i * 16), bytes}, m);
  page(0xb000n);
  assert.equal(memo.snapshot.jitMissAfterEviction, 0);
  assert.equal(compileTwoPage(memo.imports, {
    pc, bytes:Uint8Array.of(0xe2, 2, 3, 4), pageBase:0x9000n, pageBytes,
  }, m), 5);
  assert.equal(memo.snapshot.jitMissAfterEviction, 0);
  page(0x9000n);
  page(0xa000n);
  assert.equal(memo.snapshot.jitMissAfterEviction, 2);
  memo.snapshot.clear();
}

// Adaptive growth is independent of diagnostics and stops at the hard cap.
{
  const m = new WebAssembly.Memory({initial:2});
  const mock = mockImports(m);
  assert.throws(() => createLinkedMemo(mock.imports, () => m, {adaptiveWorkingSet:true}));
  assert.throws(() => createLinkedMemo(mock.imports, () => m,
    {expanded:true, largeWorkingSet:true, adaptiveWorkingSet:true}));
  const memo = createLinkedMemo(mock.imports, () => m,
    {expanded:true, adaptiveWorkingSet:true});
  const s = memo.snapshot;
  const resident = new Map();
  const bytes = Uint8Array.of(1, 2, 3, 4);
  let next = 0;
  function request(id) {
    assert.equal(compile(memo.imports, {pc:0x1000000n + BigInt(id * 16), bytes}, m), MODULE.length);
    if (resident.has(id)) resident.delete(id);
    else if (resident.size >= s.maxEntries) resident.delete(resident.keys().next().value);
    resident.set(id, true);
  }
  assert.equal(s.adaptiveWorkingSetEnabled, true);
  assert.equal(s.maxEntries, 16384);
  assert.equal(s.maxPayloadBytes, 32 * 1024 * 1024);
  for (let level = 1; level <= 4; ++level) {
    while (resident.size < s.maxEntries) request(next++);
    const victims = [...resident.keys()].slice(0, 256);
    for (let i = 0; i < 256; ++i) request(next++);
    for (const id of victims) request(id);
    assert.equal(s.adaptiveLevel, level);
    assert.equal(s.adaptiveGrowths, level);
    assert.equal(s.maxEntries, 16384 + level * 4096);
    assert.equal(s.maxPayloadBytes, (32 + level * 8) * 1024 * 1024);
    assert.ok(s.adaptiveTrackedEvictedKeys <= 65536);
  }
  assert.equal(s.adaptiveTrackedEvictedKeys, 0);
  assert.equal(s.jitMissAfterEviction, 0, 'diagnostics are disabled');
  s.clear();
  assert.equal(s.adaptiveLevel, 0);
  assert.equal(s.adaptiveEvidence, 0);
  assert.equal(s.adaptiveTrackedEvictedKeys, 0);
  assert.equal(s.maxEntries, 16384);
  assert.equal(s.maxPayloadBytes, 32 * 1024 * 1024);
  assert.equal(s.adaptiveGrowths, 4, 'growth count is cumulative');
}

// Resetting diagnostics must not discard adaptive evidence or its history.
// A status-5 page request does not count as a compiled output.
{
  const m = new WebAssembly.Memory({initial:2});
  const mock = mockImports(m);
  const memo = createLinkedMemo(mock.imports, () => m,
    {expanded:true, adaptiveWorkingSet:true, trackMissBreakdown:true});
  const s = memo.snapshot;
  const bytes = Uint8Array.of(1, 2, 3, 4);
  const pc = i => 0x1000000n + BigInt(i * 16);
  const request = i => compile(memo.imports, {pc:pc(i), bytes}, m);
  for (let i = 0; i < 16384 + 128; ++i) request(i);
  assert.equal(compile(memo.imports, {pc:pc(0), bytes:Uint8Array.of(0xe2, 2, 3, 4)}, m), 5);
  assert.equal(s.adaptiveEvidence, 0);
  for (let i = 0; i < 128; ++i) request(i);
  assert.equal(s.adaptiveEvidence, 128);
  s.resetMissBreakdown();
  assert.equal(s.adaptiveEvidence, 128);
  for (let i = 128; i < 256; ++i) request(i);
  assert.equal(s.adaptiveLevel, 1);
  assert.equal(s.adaptiveGrowths, 1);
  s.clear();
  request(0);
  assert.equal(s.adaptiveEvidence, 0);
  assert.equal(s.maxEntries, 16384);
  s.clear();
}
