// SPDX-License-Identifier: MIT
// Pure-Wasm builder synthesizing the 12 static FastMem helper functions matching
// Source/Interface/Core/JIT/IRCompiler.cpp (BuildFastMemHelper / EmitPageCacheAddress).
// Supports both shared memory64 (flags=0x07) and shared memory32 (flags=0x03).

const PAGE_CACHE_ENTRIES = 128; // offsetof(WasmMemoryPageCache, Entries)
const ENTRY_GUEST_PAGE = 128;   // Entries + offsetof(Entry, GuestPage)
const ENTRY_PERMS = 144;        // Entries + offsetof(Entry, Perms) (Perms:u32, EntryEpoch:u32)
const ENTRY_HOST_DELTA = 152;   // Entries + offsetof(Entry, HostDelta)
const FAULT_FLAG_OFFSET = 1808; // SnapshotFaultFlag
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

function emitBrIfUnlikely(body, hints) {
  if (hints) hints.push(body.length);
  body.push(0x0d, 0x00); // br_if $miss
}

function buildBranchHintSection(funcHintLists) {
  const entries = [];
  let funcCount = 0;
  for (let i = 0; i < funcHintLists.length; i++) {
    const offs = funcHintLists[i];
    if (!offs.length) continue;
    funcCount += 1;
    entries.push(...uleb(4 + i), ...uleb(offs.length));
    for (const off of offs) {
      entries.push(...uleb(off), 0x01, 0x00); // size=1, hint=0x00 (unlikely)
    }
  }
  const payload = [...encodeName('metadata.code.branch_hint'), ...uleb(funcCount), ...entries];
  return section(0, payload);
}

function emitPageCacheAddress(body, mem32, cacheLocal, seqLocal, entry32Local, { width, isLoad, probeSpan, requireRW }, hints) {
  // if (cachePtr == 0) br $miss
  body.push(0x20, cacheLocal, 0x50);
  emitBrIfUnlikely(body, hints);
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
  body.push(0x52); // i64.ne
  emitBrIfUnlikely(body, hints);
  // Check (addr - GuestPage) <= (probeSpan ? lastOffset : 4096 - width)
  body.push(0x20, 0x00, 0x20, entryLocal);
  body.push(0x29, ...memArg(3, ENTRY_GUEST_PAGE));
  body.push(0x7d); // i64.sub
  if (probeSpan) {
    body.push(0x20, 0x01); // lastOffset
  } else {
    body.push(0x42, ...sleb(PAGE_SIZE - width));
  }
  body.push(0x56); // i64.gt_u
  emitBrIfUnlikely(body, hints);
  if (mem32 && !probeSpan) {
    // Leave i32 hostPtr = (u32)HostDelta + (u32)addr directly on stack (matches IRCompiler.cpp).
    body.push(0x20, entry32Local, 0x28, ...memArg(2, ENTRY_HOST_DELTA));
    body.push(0x20, 0x00, 0xa7, 0x6a); // i32.wrap_i64(addr); i32.add
  } else {
    // Leave i64 hostPtr = addr + HostDelta on stack
    body.push(0x20, 0x00, 0x20, entryLocal);
    body.push(0x29, ...memArg(3, ENTRY_HOST_DELTA));
    body.push(0x7c); // i64.add
  }
}

function buildLoadBody(mem32, width, fallbackIdx) {
  const isVec = width === 16;
  const wrap = () => { if (mem32) body.push(0xa7); };
  const hints = [];
  // Params: (addr=0, frame=1, cache=2, seq=3, accessPC=4, completed=5)
  const body = mem32 ? [0x01, 0x01, VT_I32] : [0x00]; // mem32: 1 i32 local (6=entry32)
  body.push(0x02, 0x40); // block
  emitPageCacheAddress(body, mem32, 2, 3, 6, { width, isLoad: true, probeSpan: false, requireRW: false }, hints);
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
  return { body: [...uleb(body.length), ...body], hints };
}

function buildStoreBody(mem32, width, fallbackIdx) {
  const isVec = width === 16;
  const wrap = () => { if (mem32) body.push(0xa7); };
  const hints = [];
  // Params: (addr=0, val=1, frame=2, cache=3, seq=4, accessPC=5, completed=6)
  const body = mem32 ? [0x01, 0x01, VT_I32] : [0x00]; // mem32: 1 i32 local (7=entry32)
  body.push(0x02, 0x40); // block
  emitPageCacheAddress(body, mem32, 3, 4, 7, { width, isLoad: false, probeSpan: false, requireRW: false }, hints);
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
  return { body: [...uleb(body.length), ...body], hints };
}

function buildProbeBody(mem32, requireRW) {
  const hints = [];
  const body = mem32 ? [0x01, 0x01, VT_I32] : [0x00]; // mem32: 1 i32 local (4=entry32)
  body.push(0x02, 0x40);
  emitPageCacheAddress(body, mem32, 2, 3, 4, { width: 0, isLoad: !requireRW, probeSpan: true, requireRW }, hints);
  body.push(0x0f, 0x0b); // return; end
  body.push(0x42, 0x00, 0x0f, 0x0b); // i64.const 0; return; end
  return { body: [...uleb(body.length), ...body], hints };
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

  const built = [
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
  const branchHintSec = buildBranchHintSection(built.map((e) => e.hints));
  const codeBodies = built.map((e) => e.body);
  const codeSec = section(10, [...uleb(codeBodies.length), ...codeBodies.flat()]);

  return new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    ...typeSec,
    ...importSec,
    ...funcSec,
    ...exportSec,
    ...branchHintSec,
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
