// SPDX-License-Identifier: MIT
// Pure-Wasm builder synthesizing the 12 static FastMem helper functions matching
// Source/Interface/Core/JIT/IRCompiler.cpp (BuildFastMemHelper / EmitPageCacheAddress).
// Supports both shared memory64 (flags=0x07) and shared memory32 (flags=0x03).

const PAGE_CACHE_ENTRIES = 128; // offsetof(WasmMemoryPageCache, Entries)
const ENTRY_GUEST_PAGE = 128;   // Entries + offsetof(Entry, GuestPage)
const ENTRY_PERMS = 144;        // Entries + offsetof(Entry, Perms) (Perms:u32, EntryEpoch:u32)
const ENTRY_HOST_DELTA = 152;   // Entries + offsetof(Entry, HostDelta)
const FAULT_FLAG_OFFSET = 1808; // SnapshotFaultFlag
const FAULT_CODE_OFFSET = 1811; // SnapshotFaultCode
const FAULT_ERROR_OFFSET = 1812; // SnapshotFaultError
const ACCESS_PC_OFFSET = 4160;  // SnapshotAccessPC (SnapshotFrameSize)
const COMPLETED_OFFSET = 4168;  // SnapshotCompleted (SnapshotAccessPC + 8)
const PAGE_SIZE = 4096;
const INDEX_MASK = (16384 - 1) * 32; // 524256

function uleb(value) {
  let v = BigInt(value);
  const out = [];
  do {
    let b = Number(v & 0x7fn);
    v >>= 7n;
    if (v !== 0n) b |= 0x80;
    out.push(b);
  } while (v !== 0n);
  return out;
}

function sleb(value) {
  let v = BigInt(value);
  const out = [];
  while (true) {
    let b = Number(v & 0x7fn);
    v >>= 7n;
    const done = (v === 0n && (b & 0x40) === 0) || (v === -1n && (b & 0x40) !== 0);
    if (!done) b |= 0x80;
    out.push(b);
    if (done) return out;
  }
}

function encodeName(str) {
  const bytes = new TextEncoder().encode(str);
  return [...uleb(bytes.length), ...bytes];
}

function section(id, payload) {
  return [id, ...uleb(payload.length), ...payload];
}

function memArg(align, offset) {
  return [...uleb(align), ...uleb(offset)];
}

const VT_I32 = 0x7f;
const VT_I64 = 0x7e;
const VT_V128 = 0x7b;

export const FASTMEM_HELPER_EXPORTS = [
  'WafexFastMemLoad8',
  'WafexFastMemLoad16',
  'WafexFastMemLoad32',
  'WafexFastMemLoad64',
  'WafexFastMemLoad128',
  'WafexFastMemStore8',
  'WafexFastMemStore16',
  'WafexFastMemStore32',
  'WafexFastMemStore64',
  'WafexFastMemStore128',
  'WafexFastMemProbeReadSpan',
  'WafexFastMemProbeWriteSpan',
];

// Z2-W618: Compact 2-char Wasm import field names mapped to canonical long
// names (100% backwards-compatible: both compact and canonical names are
// accepted strictly under the same allowlists). Keeps env, memory,
// wafex_entry_pc, and __indirect_function_table unchanged.
export const COMPACT_IMPORT_TO_CANONICAL = Object.freeze({
  f0: 'WafexFastMemLoad8',
  f1: 'WafexFastMemLoad16',
  f2: 'WafexFastMemLoad32',
  f3: 'WafexFastMemLoad64',
  f4: 'WafexFastMemLoad128',
  f5: 'WafexFastMemStore8',
  f6: 'WafexFastMemStore16',
  f7: 'WafexFastMemStore32',
  f8: 'WafexFastMemStore64',
  f9: 'WafexFastMemStore128',
  fa: 'WafexFastMemProbeReadSpan',
  fb: 'WafexFastMemProbeWriteSpan',
  tp: 'WafexTailProbe',
  me: 'WafexLoadMicRefillEpoch',
  se: 'WafexResolveSmcExit',
  cr: 'WafexColdRet',
  rt: 'WafexResolveTailTarget',
  ml: 'WafexMemoryLoad',
  ms: 'WafexMemoryStore',
  ma: 'WafexMemoryAtomic',
  vl: 'WafexMemoryLoadVector',
  vs: 'WafexMemoryStoreVector',
  mc: 'WafexMemoryCAS128',
  bs: 'WafexMemoryBulkSet',
  bc: 'WafexMemoryBulkCopy',
  s4: 'WafexSSEFloat32',
  s8: 'WafexSSEFloat64',
  sh: 'WafexSSEHalfConvert',
  m4: 'WafexSSEFMA32',
  m8: 'WafexSSEFMA64',
  xb: 'WafexSoftFloatBinary',
  xc: 'WafexSoftFloatConvert',
  xi: 'WafexSoftFloatFromInteger',
  xt: 'WafexSoftFloatToInteger',
  xu: 'WafexSoftFloatUnary',
  xk: 'WafexSoftFloatCompare',
  cp: 'WafexCPUID',
  xg: 'WafexXGetBV',
  cc: 'WafexCycleCounter',
  pi: 'WafexProcessorID',
  rn: 'WafexRandom',
});

export function canonicalImportName(name) {
  return Object.hasOwn(COMPACT_IMPORT_TO_CANONICAL, name)
    ? COMPACT_IMPORT_TO_CANONICAL[name]
    : name;
}

function emitPageCacheAddress(body, mem32, cacheLocal, seqLocal, entry32Local, { width, isLoad, probeSpan, requireRW }) {
  // if (cachePtr == 0) br $miss
  body.push(0x20, cacheLocal, 0x50, 0x0d, 0x00);
  // entry = cachePtr + (((addr >> 7) ^ (addr >> 21)) & 524256)
  body.push(
    0x20, cacheLocal,
    0x20, 0x00, 0x42, ...sleb(7), 0x88,
    0x20, 0x00, 0x42, ...sleb(21), 0x88,
    0x85,
    0x42, ...sleb(INDEX_MASK), 0x83,
    0x7c,
  );
  if (mem32) {
    // Wrap entry address once into dedicated i32 local instead of wrapping 3x per hit.
    body.push(0xa7, 0x22, entry32Local);
  } else {
    body.push(0x22, cacheLocal);
  }
  const entryLocal = mem32 ? entry32Local : cacheLocal;
  // Check (epoch << 32) | requiredPerm
  const requiredPerm = requireRW ? 3n : (isLoad ? 1n : 2n);
  const permMask = 0xffffffff00000000n | requiredPerm;
  body.push(0x29, ...memArg(3, ENTRY_PERMS));
  body.push(0x42, ...sleb(BigInt.asIntN(64, permMask)), 0x83);
  body.push(0x20, seqLocal);
  if (requireRW) {
    body.push(0x42, ...sleb(2), 0x84); // | Write
  } else if (!isLoad) {
    body.push(0x42, ...sleb(3), 0x85); // ^ (Read ^ Write)
  }
  body.push(0x52, 0x0d, 0x00); // i64.ne; br_if $miss
  // Check (addr - GuestPage) <= (probeSpan ? lastOffset : 4096 - width)
  body.push(0x20, 0x00, 0x20, entryLocal);
  body.push(0x29, ...memArg(3, ENTRY_GUEST_PAGE));
  body.push(0x7d); // i64.sub
  if (probeSpan) {
    body.push(0x20, 0x01); // lastOffset
  } else {
    body.push(0x42, ...sleb(PAGE_SIZE - width));
  }
  body.push(0x56, 0x0d, 0x00); // i64.gt_u; br_if $miss
  // Leave hostPtr = addr + HostDelta on stack
  body.push(0x20, 0x00, 0x20, entryLocal);
  body.push(0x29, ...memArg(3, ENTRY_HOST_DELTA));
  body.push(0x7c); // i64.add
}

function buildLoadBody(mem32, width, fallbackIdx) {
  const isVec = width === 16;
  const wrap = () => { if (mem32) body.push(0xa7); };
  // Params: (addr=0, frame=1, cache=2, seq=3, accessPC=4, completed=5)
  const body = mem32 ? [0x01, 0x01, VT_I32] : [0x00]; // mem32: 1 i32 local (6=entry32)
  body.push(0x02, 0x40); // block
  emitPageCacheAddress(body, mem32, 2, 3, 6, { width, isLoad: true, probeSpan: false, requireRW: false });
  wrap();
  if (width === 1) body.push(0x31, ...memArg(0, 0));       // i64.load8_u
  else if (width === 2) body.push(0x33, ...memArg(0, 0));  // i64.load16_u
  else if (width === 4) body.push(0x35, ...memArg(0, 0));  // i64.load32_u
  else if (width === 8) body.push(0x29, ...memArg(0, 0));  // i64.load
  else if (isVec) body.push(0xfd, 0x00, ...memArg(0, 0));  // v128.load
  body.push(0x41, 0x00, 0x0f, 0x0b); // i32.const 0; return; end
  // miss: sink (accessPC, completed) before calling fallback(addr, frame, width), read FaultFlag
  body.push(0x20, 0x01);
  wrap();
  body.push(0x20, 0x04, 0x37, ...memArg(0, ACCESS_PC_OFFSET));
  body.push(0x20, 0x01);
  wrap();
  body.push(0x20, 0x05, 0x37, ...memArg(0, COMPLETED_OFFSET));
  body.push(0x20, 0x00, 0x20, 0x01, 0x41, ...sleb(width), 0x10, ...uleb(fallbackIdx));
  body.push(0x20, 0x01);
  wrap();
  body.push(0x2d, ...memArg(0, FAULT_FLAG_OFFSET), 0x0f, 0x0b); // i32.load8_u; return; end
  return [...uleb(body.length), ...body];
}

function buildStoreBody(mem32, width, fallbackIdx) {
  const isVec = width === 16;
  const wrap = () => { if (mem32) body.push(0xa7); };
  // Params: (addr=0, val=1, frame=2, cache=3, seq=4, accessPC=5, completed=6)
  const body = mem32 ? [0x01, 0x01, VT_I32] : [0x00]; // mem32: 1 i32 local (7=entry32)
  body.push(0x02, 0x40); // block
  emitPageCacheAddress(body, mem32, 3, 4, 7, { width, isLoad: false, probeSpan: false, requireRW: false });
  wrap();
  body.push(0x20, 0x01); // val
  if (width === 1) body.push(0x3c, ...memArg(0, 0));       // i64.store8
  else if (width === 2) body.push(0x3d, ...memArg(0, 0));  // i64.store16
  else if (width === 4) body.push(0x3e, ...memArg(0, 0));  // i64.store32
  else if (width === 8) body.push(0x37, ...memArg(0, 0));  // i64.store
  else if (isVec) body.push(0xfd, 0x0b, ...memArg(0, 0));  // v128.store
  body.push(0x41, 0x00, 0x0f, 0x0b); // i32.const 0; return; end
  // miss: sink (accessPC, completed) before calling fallback(addr, val, frame, width), read FaultFlag
  body.push(0x20, 0x02);
  wrap();
  body.push(0x20, 0x05, 0x37, ...memArg(0, ACCESS_PC_OFFSET));
  body.push(0x20, 0x02);
  wrap();
  body.push(0x20, 0x06, 0x37, ...memArg(0, COMPLETED_OFFSET));
  body.push(0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0x41, ...sleb(width), 0x10, ...uleb(fallbackIdx));
  body.push(0x20, 0x02);
  wrap();
  body.push(0x2d, ...memArg(0, FAULT_FLAG_OFFSET), 0x0f, 0x0b); // i32.load8_u; return; end
  return [...uleb(body.length), ...body];
}

function buildProbeBody(mem32, requireRW) {
  const body = mem32 ? [0x01, 0x01, VT_I32] : [0x00]; // mem32: 1 i32 local (4=entry32)
  body.push(0x02, 0x40);
  emitPageCacheAddress(body, mem32, 2, 3, 4, { width: 0, isLoad: !requireRW, probeSpan: true, requireRW });
  body.push(0x0f, 0x0b); // return; end
  body.push(0x42, 0x00, 0x0f, 0x0b); // i64.const 0; return; end
  return [...uleb(body.length), ...body];
}

/**
 * Build the raw Wasm bytes for the 12 static FastMem helper exports.
 */
export function buildFastMemHelpersWasm({ mem32Table32 = false, sharedMemory = true, minPages = 16, maxPages = 64 } = {}) {
  const types = [
    // 0: WafexMemoryLoad (i64, i64, i32) -> (i64)
    [0x60, 3, VT_I64, VT_I64, VT_I32, 1, VT_I64],
    // 1: WafexMemoryStore (i64, i64, i64, i32) -> ()
    [0x60, 4, VT_I64, VT_I64, VT_I64, VT_I32, 0],
    // 2: WafexMemoryLoadVector (i64, i64, i32) -> (v128)
    [0x60, 3, VT_I64, VT_I64, VT_I32, 1, VT_V128],
    // 3: WafexMemoryStoreVector (i64, v128, i64, i32) -> ()
    [0x60, 4, VT_I64, VT_V128, VT_I64, VT_I32, 0],
    // 4: FastMem Load8/16/32/64 (addr, frame, cache, seq, accessPC, completed) -> (i64, i32)
    [0x60, 6, VT_I64, VT_I64, VT_I64, VT_I64, VT_I64, VT_I64, 2, VT_I64, VT_I32],
    // 5: FastMem Load128 (addr, frame, cache, seq, accessPC, completed) -> (v128, i32)
    [0x60, 6, VT_I64, VT_I64, VT_I64, VT_I64, VT_I64, VT_I64, 2, VT_V128, VT_I32],
    // 6: FastMem Store8/16/32/64 (addr, val, frame, cache, seq, accessPC, completed) -> (i32)
    [0x60, 7, VT_I64, VT_I64, VT_I64, VT_I64, VT_I64, VT_I64, VT_I64, 1, VT_I32],
    // 7: FastMem Store128 (addr, val, frame, cache, seq, accessPC, completed) -> (i32)
    [0x60, 7, VT_I64, VT_V128, VT_I64, VT_I64, VT_I64, VT_I64, VT_I64, 1, VT_I32],
    // 8: FastMem ProbeReadSpan/ProbeWriteSpan (i64, i64, i64, i64) -> (i64)
    [0x60, 4, VT_I64, VT_I64, VT_I64, VT_I64, 1, VT_I64],
  ];
  const typeSec = section(1, [...uleb(types.length), ...types.flat()]);

  const memFlags = (mem32Table32 ? 0x01 : 0x05) | (sharedMemory ? 0x02 : 0x00);
  const effMax = mem32Table32 && (maxPages === 0 || maxPages > 65536) ? 65536 : maxPages;
  const effMin = minPages > effMax ? effMax : minPages;
  const importItems = [
    [...encodeName('env'), ...encodeName('memory'), 0x02, memFlags, ...uleb(effMin), ...uleb(effMax)],
    [...encodeName('env'), ...encodeName('WafexMemoryLoad'), 0x00, 0],
    [...encodeName('env'), ...encodeName('WafexMemoryStore'), 0x00, 1],
    [...encodeName('env'), ...encodeName('WafexMemoryLoadVector'), 0x00, 2],
    [...encodeName('env'), ...encodeName('WafexMemoryStoreVector'), 0x00, 3],
  ];
  const importSec = section(2, [...uleb(importItems.length), ...importItems.flat()]);

  // Defined functions start at index 4 (imports 0..3 are Load, Store, LoadVec, StoreVec).
  const funcTypes = [4, 4, 4, 4, 5, 6, 6, 6, 6, 7, 8, 8];
  const funcSec = section(3, [...uleb(funcTypes.length), ...funcTypes]);

  const exportItems = FASTMEM_HELPER_EXPORTS.map((name, i) => [
    ...encodeName(name), 0x00, ...uleb(4 + i),
  ]);
  const exportSec = section(7, [...uleb(exportItems.length), ...exportItems.flat()]);

  const codeBodies = [
    buildLoadBody(mem32Table32, 1, 0),
    buildLoadBody(mem32Table32, 2, 0),
    buildLoadBody(mem32Table32, 4, 0),
    buildLoadBody(mem32Table32, 8, 0),
    buildLoadBody(mem32Table32, 16, 2),
    buildStoreBody(mem32Table32, 1, 1),
    buildStoreBody(mem32Table32, 2, 1),
    buildStoreBody(mem32Table32, 4, 1),
    buildStoreBody(mem32Table32, 8, 1),
    buildStoreBody(mem32Table32, 16, 3),
    buildProbeBody(mem32Table32, false),
    buildProbeBody(mem32Table32, true),
  ];
  const codeSec = section(10, [...uleb(codeBodies.length), ...codeBodies.flat()]);

  return new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    ...typeSec,
    ...importSec,
    ...funcSec,
    ...exportSec,
    ...codeSec,
  ]);
}

const moduleCache = new Map();

/**
 * Instantiate all 12 static FastMem helpers bound to the given shared Memory
 * and fallback WafexMemory{Load,Store,LoadVector,StoreVector} imports.
 */
export function createFastMemHelpers({
  memory,
  mem32Table32 = false,
  sharedMemory = memory.buffer instanceof SharedArrayBuffer,
  minPages = 16,
  maxPages = 64,
  fallbackImports,
}) {
  const key = `${mem32Table32 ? 32 : 64}:${sharedMemory ? 's' : 'u'}:${minPages}:${maxPages}`;
  let mod = moduleCache.get(key);
  if (!mod) {
    const bytes = buildFastMemHelpersWasm({ mem32Table32, sharedMemory, minPages, maxPages });
    mod = new WebAssembly.Module(bytes);
    moduleCache.set(key, mod);
  }
  const inst = new WebAssembly.Instance(mod, {
    env: {
      memory,
      WafexMemoryLoad: fallbackImports.WafexMemoryLoad,
      WafexMemoryStore: fallbackImports.WafexMemoryStore,
      WafexMemoryLoadVector: fallbackImports.WafexMemoryLoadVector,
      WafexMemoryStoreVector: fallbackImports.WafexMemoryStoreVector,
    },
  });
  return inst.exports;
}

export const FASTMEM_ABI = {
  PAGE_CACHE_ENTRIES,
  ENTRY_GUEST_PAGE,
  ENTRY_PERMS,
  ENTRY_HOST_DELTA,
  FAULT_FLAG_OFFSET,
  ACCESS_PC_OFFSET,
  COMPLETED_OFFSET,
  PAGE_SIZE,
  INDEX_MASK,
};

// Z2-W616: Hoisted 2-way WasmTailCache probe helper matching
// Source/Interface/Core/JIT/IRCompiler.cpp BuildTailProbeHelper
// (CheckCsIdx=false, Pure64Bit=true).
const TAIL_CACHE_PTR_OFFSET = 3344; // CpuStateFrame::Pointers.L2Pointer
const TAIL_EPOCH_PTR_OFFSET = 1920; // CpuStateFrame::Pointers.MonoBackpatcherWrite
const TAIL_CACHE_ENTRIES = 64;      // offsetof(WafexInlineWasmTailCache, entries)
const TAIL_CACHE_HASH_MUL = BigInt.asIntN(64, 0x9e3779b97f4a7c15n);
const TAIL_CACHE_BYTE_OFFSET_SHIFT = 44;
const TAIL_CACHE_SET_BYTE_MASK = (32768 - 1) * 32; // 1048544
const TAIL_ENTRY_STRIDE = 16;
const TAIL_ENTRY_SLOT = 8;

export const TAIL_PROBE_EXPORT = 'WafexTailProbe';
export const MIC_REFILL_EPOCH_EXPORT = 'WafexLoadMicRefillEpoch';
export const SMC_EXIT_EXPORT = 'WafexResolveSmcExit';
export const TAIL_HELPER_EXPORTS = [TAIL_PROBE_EXPORT, MIC_REFILL_EPOCH_EXPORT, SMC_EXIT_EXPORT];

export const TAIL_PROBE_ABI = {
  TAIL_CACHE_PTR_OFFSET,
  TAIL_EPOCH_PTR_OFFSET,
  TAIL_CACHE_ENTRIES,
  TAIL_CACHE_BYTE_OFFSET_SHIFT,
  TAIL_CACHE_SET_BYTE_MASK,
  TAIL_ENTRY_STRIDE,
  TAIL_ENTRY_SLOT,
};

function buildTailProbeBody(mem32) {
  // Params: (0: frame i64, 1: newRip i64) -> (mem32 ? i32 : i64)
  // Locals: 2=cachePtr(i64), 3=slot(i64), 4=ep64(i64),
  //   mem64: 5=entryPtr(i64)
  //   mem32: 5=frame32(i32), 6=entry32(i32)
  const body = mem32
    ? [0x02, 0x03, VT_I64, 0x02, VT_I32]
    : [0x01, 0x04, VT_I64];
  const frameAddr = mem32 ? 5 : 0;
  const entryLocal = mem32 ? 6 : 5;
  const wrap = () => { if (mem32) body.push(0xa7); };
  if (mem32) {
    body.push(0x20, 0x00, 0xa7, 0x21, 5); // frame32 = i32.wrap_i64(frame)
  }
  body.push(0x02, 0x40); // block $miss
  // cachePtr = *(u64*)(frame + 3344); if (!cachePtr) br $miss
  body.push(0x20, frameAddr, 0x29, ...memArg(3, TAIL_CACHE_PTR_OFFSET), 0x22, 2, 0x50, 0x0d, 0x00);
  // entry = cachePtr + (((newRip * HASH_MUL) >> 44) & SET_BYTE_MASK)
  body.push(
    0x20, 1,
    0x42, ...sleb(TAIL_CACHE_HASH_MUL), 0x7e, // i64.mul
    0x42, ...sleb(TAIL_CACHE_BYTE_OFFSET_SHIFT), 0x88, // i64.shr_u
    0x42, ...sleb(TAIL_CACHE_SET_BYTE_MASK), 0x83, // i64.and
    0x20, 2, 0x7c, // i64.add
  );
  if (mem32) body.push(0xa7);
  body.push(0x21, entryLocal);
  // epPtr = *(u64*)(frame + 1920); if (!epPtr) br $miss
  body.push(0x20, frameAddr, 0x29, ...memArg(3, TAIL_EPOCH_PTR_OFFSET), 0x22, 4, 0x50, 0x0d, 0x00);
  // ep64 = *(u64*)(epPtr); if (!ep64) br $miss
  body.push(0x20, 4);
  wrap();
  body.push(0x29, ...memArg(3, 0), 0x22, 4, 0x50, 0x0d, 0x00);
  // Helper: compare packed upper 32-bit epoch against (u32)ep64, miss or return slot
  const emitEpochAndReturn = (slotOff, missDepth) => {
    body.push(0x20, entryLocal, 0x29, ...memArg(3, slotOff), 0x22, 3);
    body.push(0x42, ...sleb(32), 0x88); // i64.shr_u
    body.push(0x20, 4, 0xa7, 0xad); // i32.wrap_i64; i64.extend_i32_u
    body.push(0x52, 0x0d, missDepth); // i64.ne; br_if $miss
    body.push(0x20, 3, 0xa7); // i32.wrap_i64(slot)
    if (!mem32) body.push(0xad); // i64.extend_i32_u
    body.push(0x0f); // return
  };
  // Way 0 (MRU)
  body.push(0x20, entryLocal, 0x29, ...memArg(3, TAIL_CACHE_ENTRIES), 0x20, 1, 0x51); // i64.eq
  body.push(0x04, 0x40); // if
  emitEpochAndReturn(TAIL_CACHE_ENTRIES + TAIL_ENTRY_SLOT, 1);
  body.push(0x0b); // end if
  // Way 1 (LRU)
  body.push(0x20, entryLocal, 0x29, ...memArg(3, TAIL_CACHE_ENTRIES + TAIL_ENTRY_STRIDE), 0x20, 1, 0x52, 0x0d, 0x00); // i64.ne; br_if $miss
  emitEpochAndReturn(TAIL_CACHE_ENTRIES + TAIL_ENTRY_STRIDE + TAIL_ENTRY_SLOT, 0);
  body.push(0x0b); // end block $miss
  // Fallback: call WafexResolveTailTarget(frame)
  body.push(0x20, 0, 0x10, 0x00);
  if (mem32) body.push(0xa7);
  body.push(0x0b); // end func
  return [...uleb(body.length), ...body];
}

function buildLoadMicRefillEpochBody(mem32) {
  // (0: frame i64) -> i64 (0 on invalid/unbound/epoch-mismatch, else ep64)
  // Locals: 1=cachePtr(i64), 2=ep(i64), mem32: 3=frame32(i32)
  const body = mem32
    ? [0x02, 0x02, VT_I64, 0x01, VT_I32]
    : [0x01, 0x02, VT_I64];
  const frameAddr = mem32 ? 3 : 0;
  const wrap = () => { if (mem32) body.push(0xa7); };
  if (mem32) body.push(0x20, 0x00, 0xa7, 0x21, 3);
  body.push(0x02, 0x40); // block $fail
  body.push(0x20, frameAddr, 0x29, ...memArg(3, TAIL_CACHE_PTR_OFFSET), 0x22, 1, 0x50, 0x0d, 0x00);
  body.push(0x20, frameAddr, 0x29, ...memArg(3, TAIL_EPOCH_PTR_OFFSET), 0x22, 2, 0x50, 0x0d, 0x00);
  body.push(0x20, 2);
  wrap();
  body.push(0x29, ...memArg(3, 0), 0x22, 2, 0xa7, 0x45, 0x0d, 0x00); // (u32)ep == 0
  body.push(0x20, 1);
  wrap();
  body.push(0x29, ...memArg(3, 0), 0x20, 2, 0x52, 0x0d, 0x00); // LocalEpoch != ep
  body.push(0x20, 2, 0x0f);
  body.push(0x0b); // end $fail
  body.push(0x42, 0x00, 0x0b); // return 0
  return [...uleb(body.length), ...body];
}

function buildResolveSmcExitBody(mem32) {
  // (0: frame i64, 1: payload i64) -> i64 (0 = keep ActiveRIP, else new ActiveRIP)
  // Matches IRCompiler.cpp SharedSmcColdExit (HasPotentialGuestStore=true).
  // Locals: 2=low(i64), 3=outRip(i64), mem32: 4=frame32(i32)
  const body = mem32
    ? [0x02, 0x02, VT_I64, 0x01, VT_I32]
    : [0x01, 0x02, VT_I64];
  const frameAddr = mem32 ? 4 : 0;
  if (mem32) body.push(0x20, 0x00, 0xa7, 0x21, 4);
  body.push(0x20, 1, 0x21, 2, 0x42, 0x00, 0x21, 3); // low = payload; outRip = 0
  // if (payload <u 32)
  body.push(0x20, 1, 0x42, ...sleb(32), 0x54, 0x04, 0x40);
  body.push(0x20, frameAddr, 0x29, ...memArg(0, ACCESS_PC_OFFSET), 0x21, 3); // outRip = frame[4160]
  body.push(0x20, 1, 0x42, ...sleb(0x0f), 0x83, 0x22, 2); // low = payload & 0x0f
  body.push(0x50, 0x45, 0x04, 0x40); // if (low != 0)
  body.push(0x20, 3, 0x20, 2, 0x7c, 0x21, 2); // low = outRip + low
  body.push(0x0b); // end if (low != 0)
  body.push(0x0b); // end if (payload < 32)
  // if (frame[1811] == 0x53 && frame[1812] == 0x5802)
  body.push(
    0x20, frameAddr, 0x2d, ...memArg(0, FAULT_CODE_OFFSET), 0x41, ...sleb(0x53), 0x46,
    0x20, frameAddr, 0x2f, ...memArg(0, FAULT_ERROR_OFFSET), 0x41, ...sleb(0x5802), 0x46,
    0x71,
    0x04, 0x40,
  );
  body.push(0x20, 2, 0x50, 0x04, 0x40); // if (low == 0)
  body.push(0x20, frameAddr, 0x41, 0x00, 0x3a, ...memArg(0, FAULT_FLAG_OFFSET)); // frame[1808] = 0
  body.push(0x05); // else
  body.push(
    0x20, frameAddr, 0x20, frameAddr, 0x29, ...memArg(0, COMPLETED_OFFSET),
    0x42, 0x01, 0x7c, 0x37, ...memArg(0, COMPLETED_OFFSET), // frame[4168] += 1
  );
  body.push(0x20, 2, 0x21, 3); // outRip = low
  body.push(0x0b); // end if (low == 0)
  body.push(0x0b); // end if (SMC)
  body.push(0x20, 3, 0x0b); // return outRip
  return [...uleb(body.length), ...body];
}

export function buildTailProbeWasm({ mem32Table32 = false, sharedMemory = true, minPages = 16, maxPages = 64 } = {}) {
  const retType = mem32Table32 ? VT_I32 : VT_I64;
  const types = [
    // 0: (i64) -> i64 (WafexResolveTailTarget, WafexLoadMicRefillEpoch)
    [0x60, 1, VT_I64, 1, VT_I64],
    // 1: WafexTailProbe(i64, i64) -> (i32 on mem32, i64 on mem64)
    [0x60, 2, VT_I64, VT_I64, 1, retType],
    // 2: WafexResolveSmcExit(i64, i64) -> i64
    [0x60, 2, VT_I64, VT_I64, 1, VT_I64],
  ];
  const typeSec = section(1, [...uleb(types.length), ...types.flat()]);
  const memFlags = (mem32Table32 ? 0x01 : 0x05) | (sharedMemory ? 0x02 : 0x00);
  const effMax = mem32Table32 && (maxPages === 0 || maxPages > 65536) ? 65536 : maxPages;
  const effMin = minPages > effMax ? effMax : minPages;
  const importItems = [
    [...encodeName('env'), ...encodeName('memory'), 0x02, memFlags, ...uleb(effMin), ...uleb(effMax)],
    [...encodeName('env'), ...encodeName('WafexResolveTailTarget'), 0x00, 0],
  ];
  const importSec = section(2, [...uleb(importItems.length), ...importItems.flat()]);
  const funcSec = section(3, [3, 1, 0, 2]);
  const exportItems = TAIL_HELPER_EXPORTS.map((name, i) => [
    ...encodeName(name), 0x00, ...uleb(1 + i),
  ]);
  const exportSec = section(7, [...uleb(exportItems.length), ...exportItems.flat()]);
  const codeBodies = [
    buildTailProbeBody(mem32Table32),
    buildLoadMicRefillEpochBody(mem32Table32),
    buildResolveSmcExitBody(mem32Table32),
  ];
  const codeSec = section(10, [...uleb(codeBodies.length), ...codeBodies.flat()]);
  return new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    ...typeSec,
    ...importSec,
    ...funcSec,
    ...exportSec,
    ...codeSec,
  ]);
}

const tailProbeModuleCache = new Map();

export function createTailProbeHelper({
  memory,
  mem32Table32 = false,
  sharedMemory = memory.buffer instanceof SharedArrayBuffer,
  minPages = 16,
  maxPages = 64,
  resolveTailTarget,
}) {
  const key = `${mem32Table32 ? 32 : 64}:${sharedMemory ? 's' : 'u'}:${minPages}:${maxPages}`;
  let mod = tailProbeModuleCache.get(key);
  if (!mod) {
    const bytes = buildTailProbeWasm({ mem32Table32, sharedMemory, minPages, maxPages });
    mod = new WebAssembly.Module(bytes);
    tailProbeModuleCache.set(key, mod);
  }
  const inst = new WebAssembly.Instance(mod, {
    env: {
      memory,
      WafexResolveTailTarget: resolveTailTarget,
    },
  });
  return inst.exports;
}

// Z2-W619: Hoisted WafexColdRet helper matching IRCompiler.cpp BuildColdRetHelper
// (SinkSnapshotLocation=true, SnapshotMode=true, ExactInsnBudgetMode checked dynamically).
const COLD_RET_RIP_OFFSET = 24;
const COLD_RET_RSP_OFFSET = 64;     // State.gregs[REG_RSP] (32 + 4 * 8)
const COLD_RET_NZCV_OFFSET = 1008;  // State.flags[RFLAG_NZCV_LOC]
const COLD_RET_PCACHE_OFFSET = 3256; // Pointers.DispatcherLoopTopEnterEC
const COLD_RET_SEQTAG_OFFSET = 3264; // Pointers.DispatcherLoopTopEnterECFillSRA
const COLD_RET_BUDGET_OFFSET = 4112; // CooperativeDispatchBudget
const SNAPSHOT_TRANSLATION_MISS = 0x57465801;

export const COLD_RET_EXPORT = 'WafexColdRet';

function buildColdRetBody(mem32) {
  // Params: (0: frame i64, 1: faultRip i64, 2: flagsAndBudget i64) -> i64
  // Locals: 3=rsp(i64), 4=poppedRip(i64), 5=fault(i32), 6=cachePtr/slot(i64), 7=seqTag(i64)
  //   mem32 adds 8=frame32(i32)
  const body = mem32
    ? [0x04, 0x02, VT_I64, 0x01, VT_I32, 0x02, VT_I64, 0x01, VT_I32]
    : [0x03, 0x02, VT_I64, 0x01, VT_I32, 0x02, VT_I64];
  const frameAddr = mem32 ? 8 : 0;
  if (mem32) body.push(0x20, 0x00, 0xa7, 0x21, 8);
  // rsp = *(u64*)(frame + 64); cachePtr = *(u64*)(frame + 3256); seqTag = *(u64*)(frame + 3264)
  body.push(0x20, frameAddr, 0x29, ...memArg(3, COLD_RET_RSP_OFFSET), 0x21, 3);
  body.push(0x20, frameAddr, 0x29, ...memArg(3, COLD_RET_PCACHE_OFFSET), 0x21, 6);
  body.push(0x20, frameAddr, 0x29, ...memArg(3, COLD_RET_SEQTAG_OFFSET), 0x21, 7);
  // (poppedRip, fault) = WafexFastMemLoad64(rsp, frame, cachePtr, seqTag, faultRip, flagsAndBudget >> 33)
  body.push(
    0x20, 3, 0x20, 0, 0x20, 6, 0x20, 7, 0x20, 1,
    0x20, 2, 0x42, ...sleb(33), 0x88,
    0x10, 0x00,
    0x21, 5, 0x21, 4,
  );
  // if (fault != 0)
  body.push(0x20, 5, 0x04, 0x40);
  // if ((flagsAndBudget >> 32) & 1) frame[1008] ^= (1 << 29)
  body.push(
    0x20, 2, 0x42, ...sleb(32), 0x88, 0x42, 0x01, 0x83, 0xa7,
    0x04, 0x40,
    0x20, frameAddr, 0x20, frameAddr,
    0x28, ...memArg(2, COLD_RET_NZCV_OFFSET),
    0x41, ...sleb(1 << 29), 0x73,
    0x36, ...memArg(2, COLD_RET_NZCV_OFFSET),
    0x0b,
  );
  // frame[24] = faultRip; return SnapshotTranslationMiss
  body.push(0x20, frameAddr, 0x20, 1, 0x37, ...memArg(3, COLD_RET_RIP_OFFSET));
  body.push(0x42, ...sleb(SNAPSHOT_TRANSLATION_MISS), 0x0f, 0x0b);
  // frame[64] = rsp + 8
  body.push(0x20, frameAddr, 0x20, 3, 0x42, 0x08, 0x7c, 0x37, ...memArg(3, COLD_RET_RSP_OFFSET));
  // if ((i32)flagsAndBudget != 0) frame[4112] -= (i32)flagsAndBudget
  body.push(
    0x20, 2, 0xa7, 0x04, 0x40,
    0x20, frameAddr, 0x20, frameAddr,
    0x28, ...memArg(2, COLD_RET_BUDGET_OFFSET),
    0x20, 2, 0xa7, 0x6b,
    0x36, ...memArg(2, COLD_RET_BUDGET_OFFSET),
    0x0b,
  );
  // frame[24] = poppedRip
  body.push(0x20, frameAddr, 0x20, 4, 0x37, ...memArg(3, COLD_RET_RIP_OFFSET));
  // slot = WafexTailProbe(frame, poppedRip); if (slot != 0) return_call_indirect(frame, slot)
  body.push(0x20, 0, 0x20, 4, 0x10, 0x01);
  if (mem32) {
    body.push(0x22, 5, 0x04, 0x40, 0x20, 0, 0x20, 5, 0x13, 0x00, 0x00, 0x0b);
  } else {
    body.push(0x22, 6, 0x50, 0x45, 0x04, 0x40, 0x20, 0, 0x20, 6, 0x13, 0x00, 0x00, 0x0b);
  }
  // return WasmExitReason::Continue (0)
  body.push(0x42, 0x00, 0x0f, 0x0b);
  return [...uleb(body.length), ...body];
}

export function buildColdRetWasm({ mem32Table32 = false, sharedMemory = true, minPages = 16, maxPages = 64 } = {}) {
  const slotType = mem32Table32 ? VT_I32 : VT_I64;
  const types = [
    // 0: tail block ABI (i64) -> i64
    [0x60, 1, VT_I64, 1, VT_I64],
    // 1: f3 WafexFastMemLoad64 (i64x6) -> (i64, i32)
    [0x60, 6, VT_I64, VT_I64, VT_I64, VT_I64, VT_I64, VT_I64, 2, VT_I64, VT_I32],
    // 2: tp WafexTailProbe (i64, i64) -> slot
    [0x60, 2, VT_I64, VT_I64, 1, slotType],
    // 3: cr WafexColdRet (i64, i64, i64) -> i64
    [0x60, 3, VT_I64, VT_I64, VT_I64, 1, VT_I64],
  ];
  const typeSec = section(1, [...uleb(types.length), ...types.flat()]);
  const memFlags = (mem32Table32 ? 0x01 : 0x05) | (sharedMemory ? 0x02 : 0x00);
  const effMax = mem32Table32 && (maxPages === 0 || maxPages > 65536) ? 65536 : maxPages;
  const effMin = minPages > effMax ? effMax : minPages;
  const importItems = [
    [...encodeName('env'), ...encodeName('memory'), 0x02, memFlags, ...uleb(effMin), ...uleb(effMax)],
    [...encodeName('env'), ...encodeName('__indirect_function_table'), 0x01, 0x70, mem32Table32 ? 0x00 : 0x04, 0x00],
    [...encodeName('env'), ...encodeName('f3'), 0x00, 1],
    [...encodeName('env'), ...encodeName('tp'), 0x00, 2],
  ];
  const importSec = section(2, [...uleb(importItems.length), ...importItems.flat()]);
  const funcSec = section(3, [1, 3]);
  const exportSec = section(7, [1, ...encodeName(COLD_RET_EXPORT), 0x00, 2]);
  const codeSec = section(10, [1, ...buildColdRetBody(mem32Table32)]);
  return new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    ...typeSec,
    ...importSec,
    ...funcSec,
    ...exportSec,
    ...codeSec,
  ]);
}

const coldRetModuleCache = new Map();

export function createColdRetHelper({
  memory,
  table,
  fastMemLoad64,
  tailProbe,
  mem32Table32 = false,
  sharedMemory = memory.buffer instanceof SharedArrayBuffer,
  minPages = 16,
  maxPages = 64,
}) {
  const key = `${mem32Table32 ? 32 : 64}:${sharedMemory ? 's' : 'u'}:${minPages}:${maxPages}`;
  let mod = coldRetModuleCache.get(key);
  if (!mod) {
    const bytes = buildColdRetWasm({ mem32Table32, sharedMemory, minPages, maxPages });
    mod = new WebAssembly.Module(bytes);
    coldRetModuleCache.set(key, mod);
  }
  const inst = new WebAssembly.Instance(mod, {
    env: {
      memory,
      __indirect_function_table: table,
      f3: fastMemLoad64,
      tp: tailProbe,
    },
  });
  return inst.exports;
}
