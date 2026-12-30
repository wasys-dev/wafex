// SPDX-License-Identifier: MIT
// Live unit test for runtime/fastmem-helpers-wasm.mjs across ALL 12 hoisted
// FastMem helpers on BOTH shared memory64 and shared memory32.
import assert from 'node:assert/strict';
import {
  buildFastMemHelpersWasm,
  buildTailProbeWasm,
  buildColdRetWasm,
  createFastMemHelpers,
  createTailProbeHelper,
  createColdRetHelper,
  FASTMEM_ABI,
  FASTMEM_HELPER_EXPORTS,
  COMPACT_IMPORT_TO_CANONICAL,
  canonicalImportName,
  TAIL_PROBE_ABI,
  TAIL_PROBE_EXPORT,
  MIC_REFILL_EPOCH_EXPORT,
  SMC_EXIT_EXPORT,
  COLD_RET_EXPORT,
} from '../runtime/fastmem-helpers-wasm.mjs';
import { instantiateMemoryBlock } from '../runtime/snapshot-block.mjs';

function makeV128Bridge(memory, mem32) {
  const memFlags = mem32 ? 0x03 : 0x07;
  const wrap = mem32 ? [0xa7] : [];
  // Pure-Wasm v128 fallback helpers that increment a u32 miss counter at offset 0x10400.
  // (i64, i64, i32) -> v128   and   (i64, v128, i64, i32) -> ()
  const ldv = [
    0x00,
    0x41, 0x80, 0x88, 0x04, // i32.const 0x10400
    0x41, 0x80, 0x88, 0x04,
    0x28, 0x02, 0x00, 0x41, 0x01, 0x6a, 0x36, 0x02, 0x00, // miss_counter++
    0x41, 0x80, 0x84, 0x04, // i32.const 0x10200
    ...(mem32 ? [] : [0xad]), // i64.extend_i32_u for mem64
    0xfd, 0x00, 0x00, 0x00, // v128.load
    0x0b,
  ];
  const stv = [
    0x00,
    0x41, 0x80, 0x88, 0x04,
    0x41, 0x80, 0x88, 0x04,
    0x28, 0x02, 0x00, 0x41, 0x01, 0x6a, 0x36, 0x02, 0x00,
    0x41, 0x80, 0x86, 0x04, // i32.const 0x10300
    ...(mem32 ? [] : [0xad]),
    0x20, 0x01, 0xfd, 0x0b, 0x00, 0x00, // v128.store
    0x0b,
  ];
  if (!mem32) {
    // Prefix counter load/store addresses with i64.extend_i32_u on mem64.
    const ldv64 = [
      0x00,
      0x42, 0x80, 0x88, 0x04,
      0x42, 0x80, 0x88, 0x04,
      0x28, 0x02, 0x00, 0x41, 0x01, 0x6a, 0x36, 0x02, 0x00,
      0x42, 0x80, 0x84, 0x04,
      0xfd, 0x00, 0x00, 0x00,
      0x0b,
    ];
    const stv64 = [
      0x00,
      0x42, 0x80, 0x88, 0x04,
      0x42, 0x80, 0x88, 0x04,
      0x28, 0x02, 0x00, 0x41, 0x01, 0x6a, 0x36, 0x02, 0x00,
      0x42, 0x80, 0x86, 0x04,
      0x20, 0x01, 0xfd, 0x0b, 0x00, 0x00,
      0x0b,
    ];
    const code = [0x02, ldv64.length, ...ldv64, stv64.length, ...stv64];
    const bytes = new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x01, 0x0f, 0x02,
      0x60, 3, 0x7e, 0x7e, 0x7f, 1, 0x7b,
      0x60, 4, 0x7e, 0x7b, 0x7e, 0x7f, 0,
      0x02, 16, 1, 3, 101, 110, 118, 6, 109, 101, 109, 111, 114, 121, 2, memFlags, 16, 64,
      0x03, 3, 2, 0, 1,
      0x07, 15, 2, 4, 108, 100, 118, 49, 0, 0, 4, 115, 116, 118, 49, 0, 1,
      0x0a, code.length, ...code,
    ]);
    const inst = new WebAssembly.Instance(new WebAssembly.Module(bytes), { env: { memory } });
    return { ldv: inst.exports.ldv1, stv: inst.exports.stv1 };
  }
  void wrap;
  const code = [0x02, ldv.length, ...ldv, stv.length, ...stv];
  const bytes = new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x0f, 0x02,
    0x60, 3, 0x7e, 0x7e, 0x7f, 1, 0x7b,
    0x60, 4, 0x7e, 0x7b, 0x7e, 0x7f, 0,
    0x02, 16, 1, 3, 101, 110, 118, 6, 109, 101, 109, 111, 114, 121, 2, memFlags, 16, 64,
    0x03, 3, 2, 0, 1,
    0x07, 15, 2, 4, 108, 100, 118, 49, 0, 0, 4, 115, 116, 118, 49, 0, 1,
    0x0a, code.length, ...code,
  ]);
  const inst = new WebAssembly.Instance(new WebAssembly.Module(bytes), { env: { memory } });
  return { ldv: inst.exports.ldv1, stv: inst.exports.stv1 };
}

function makeVec128Caller(memory, helpers, mem32) {
  const memFlags = mem32 ? 0x03 : 0x07;
  const wrap = mem32 ? [0xa7] : [];
  // test_st128(srcHost, guestAddr, frame, cache, seq, accessPC, completed) -> fault:i32
  const stBody = [
    0x00,
    0x20, 0x01, // guestAddr
    0x20, 0x00, ...wrap, 0xfd, 0x00, 0x00, 0x00, // v128.load srcHost
    0x20, 0x02, 0x20, 0x03, 0x20, 0x04, 0x20, 0x05, 0x20, 0x06,
    0x10, 0x01, // call WafexFastMemStore128
    0x0b,
  ];
  // test_ld128(dstHost, guestAddr, frame, cache, seq, accessPC, completed) -> fault:i32
  const ldClean = [
    0x02, 0x01, 0x7f, 0x01, 0x7b,
    0x20, 0x01, 0x20, 0x02, 0x20, 0x03, 0x20, 0x04, 0x20, 0x05, 0x20, 0x06,
    0x10, 0x00, // (v128, i32)
    0x21, 0x07, // local.set fault
    0x21, 0x08, // local.set vec
    0x20, 0x00, ...wrap, 0x20, 0x08, 0xfd, 0x0b, 0x00, 0x00, // v128.store dstHost, vec
    0x20, 0x07, // return fault
    0x0b,
  ];
  const typePayload = [
    3,
    0x60, 6, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 2, 0x7b, 0x7f, // type 0: Load128
    0x60, 7, 0x7e, 0x7b, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7f, // type 1: Store128
    0x60, 7, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7f, // type 2: test_ld128 / test_st128
  ];
  const code = [0x02, ldClean.length, ...ldClean, stBody.length, ...stBody];
  const bytes = new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    0x01, typePayload.length, ...typePayload,
    0x02, 21, 3,
    1, 0x65, 1, 0x6c, 0x00, 0, // e.l
    1, 0x65, 1, 0x73, 0x00, 1, // e.s
    1, 0x65, 1, 0x6d, 0x02, memFlags, 16, 64, // e.m
    0x03, 3, 2, 2, 2,
    0x07, 11, 2, 2, 108, 100, 0, 2, 2, 115, 116, 0, 3,
    0x0a, code.length, ...code,
  ]);
  return new WebAssembly.Instance(new WebAssembly.Module(bytes), {
    e: { l: helpers.WafexFastMemLoad128, s: helpers.WafexFastMemStore128, m: memory },
  }).exports;
}

function pageIndex(guestPage) {
  return Number((((guestPage >> 12n) ^ (guestPage >> 26n)) & 16383n) * 32n);
}

function runSuite(mem32) {
  const bytes = buildFastMemHelpersWasm({ mem32Table32: mem32, minPages: 16, maxPages: 64 });
  assert(WebAssembly.validate(bytes), `helpers module failed validate for mem32=${mem32}`);

  const memory = mem32
    ? new WebAssembly.Memory({ initial: 16, maximum: 64, shared: true })
    : new WebAssembly.Memory({ address: 'i64', shared: true, initial: 16n, maximum: 64n });
  const dv = new DataView(memory.buffer);
  const u8 = new Uint8Array(memory.buffer);

  const framePtr = 0x1000n;
  const cachePtr = 0x3000n;
  const guestPage = 0x400000n;
  const hostPage = 0x10000n;
  const epoch = 7n;
  const seqReadTag = (epoch << 32n) | 1n;

  // Populate 1 TLB entry for guestPage -> hostPage with R|W (3) and epoch=7.
  const entryAddr = Number(cachePtr) + FASTMEM_ABI.PAGE_CACHE_ENTRIES + pageIndex(guestPage);
  dv.setBigUint64(entryAddr + 0, guestPage, true);             // GuestPage
  dv.setBigUint64(entryAddr + 8, hostPage, true);              // HostPage
  dv.setUint32(entryAddr + 16, 3, true);                       // Perms = Read|Write
  dv.setUint32(entryAddr + 20, Number(epoch), true);           // EntryEpoch
  dv.setBigInt64(entryAddr + 24, hostPage - guestPage, true);  // HostDelta

  const v128Bridge = makeV128Bridge(memory, mem32);
  let fallbackCalls = 0;
  let lastFallback = null;
  const fallbackImports = {
    WafexMemoryLoad(addr, frame, width) {
      fallbackCalls += 1;
      lastFallback = { kind: 'load', addr, frame, width };
      dv.setUint8(Number(frame) + FASTMEM_ABI.FAULT_FLAG_OFFSET, 0);
      return 0xdeadbeefcafebaben;
    },
    WafexMemoryStore(addr, val, frame, width) {
      fallbackCalls += 1;
      lastFallback = { kind: 'store', addr, val, frame, width };
      dv.setUint8(Number(frame) + FASTMEM_ABI.FAULT_FLAG_OFFSET, 0);
    },
    WafexMemoryLoadVector: v128Bridge.ldv,
    WafexMemoryStoreVector: v128Bridge.stv,
  };

  const helpers = createFastMemHelpers({ memory, mem32Table32: mem32, minPages: 16, maxPages: 64, fallbackImports });
  for (const name of FASTMEM_HELPER_EXPORTS) {
    assert.equal(typeof helpers[name], 'function', `missing export ${name}`);
  }

  const sentinelPC = 0x1122334455667788n;
  const sentinelDone = 0x99aabbccddeeff00n;
  const accPCOff = Number(framePtr) + FASTMEM_ABI.ACCESS_PC_OFFSET;
  const doneOff = Number(framePtr) + FASTMEM_ABI.COMPLETED_OFFSET;
  dv.setBigUint64(accPCOff, sentinelPC, true);
  dv.setBigUint64(doneOff, sentinelDone, true);

  // --- TLB HIT fast paths (fallbackCalls must remain 0, +4160/+4168 untouched) ---
  assert.equal(helpers.WafexFastMemStore8(guestPage + 0n, 0xabn, framePtr, cachePtr, seqReadTag, 0x101n, 1n), 0);
  assert.equal(helpers.WafexFastMemStore16(guestPage + 2n, 0xcdefn, framePtr, cachePtr, seqReadTag, 0x102n, 2n), 0);
  assert.equal(helpers.WafexFastMemStore32(guestPage + 4n, 0x12345678n, framePtr, cachePtr, seqReadTag, 0x103n, 3n), 0);
  assert.equal(helpers.WafexFastMemStore64(guestPage + 8n, 0x0102030405060708n, framePtr, cachePtr, seqReadTag, 0x104n, 4n), 0);

  assert.deepEqual(helpers.WafexFastMemLoad8(guestPage + 0n, framePtr, cachePtr, seqReadTag, 0x201n, 11n), [0xabn, 0]);
  assert.deepEqual(helpers.WafexFastMemLoad16(guestPage + 2n, framePtr, cachePtr, seqReadTag, 0x202n, 12n), [0xcdefn, 0]);
  assert.deepEqual(helpers.WafexFastMemLoad32(guestPage + 4n, framePtr, cachePtr, seqReadTag, 0x203n, 13n), [0x12345678n, 0]);
  assert.deepEqual(helpers.WafexFastMemLoad64(guestPage + 8n, framePtr, cachePtr, seqReadTag, 0x204n, 14n), [0x0102030405060708n, 0]);

  assert.equal(helpers.WafexFastMemProbeReadSpan(guestPage + 16n, 64n, cachePtr, seqReadTag), hostPage + 16n);
  assert.equal(helpers.WafexFastMemProbeWriteSpan(guestPage + 16n, 64n, cachePtr, seqReadTag), hostPage + 16n);

  // 128-bit Load128 / Store128 hit via tiny Wasm caller (no v128 across JS)
  const vecCaller = makeVec128Caller(memory, helpers, mem32);
  const srcHost = hostPage + 0x100n;
  const dstHost = hostPage + 0x120n;
  [11, 22, 33, 44].forEach((v, i) => dv.setInt32(Number(srcHost) + i * 4, v, true));
  assert.equal(vecCaller.st(srcHost, guestPage + 0x40n, framePtr, cachePtr, seqReadTag, 0x301n, 21n), 0);
  assert.equal(vecCaller.ld(dstHost, guestPage + 0x40n, framePtr, cachePtr, seqReadTag, 0x302n, 22n), 0);
  assert.deepEqual([0, 1, 2, 3].map((i) => dv.getInt32(Number(dstHost) + i * 4, true)), [11, 22, 33, 44]);
  assert.equal(fallbackCalls, 0, 'TLB hit path must not call fallbackImports');
  assert.equal(dv.getBigUint64(accPCOff, true), sentinelPC, 'TLB hit must not write SnapshotAccessPC');
  assert.equal(dv.getBigUint64(doneOff, true), sentinelDone, 'TLB hit must not write SnapshotCompleted');

  // --- TLB MISS / cross-page slow paths (fallbackCalls must increment AND +4160/+4168 must update) ---
  const staleTag = ((epoch - 1n) << 32n) | 1n;
  assert.equal(helpers.WafexFastMemProbeReadSpan(guestPage + 16n, 64n, cachePtr, staleTag), 0n);
  assert.equal(helpers.WafexFastMemProbeWriteSpan(guestPage + 4090n, 16n, cachePtr, seqReadTag), 0n); // cross-page
  const missLoad = helpers.WafexFastMemLoad64(guestPage + 4092n, framePtr, cachePtr, seqReadTag, 0x401000n, 0x100000007n); // cross-page
  assert.equal(missLoad[1], 0);
  assert.equal(BigInt.asUintN(64, missLoad[0]), 0xdeadbeefcafebaben);
  assert.equal(fallbackCalls, 1);
  assert.equal(lastFallback.kind, 'load');
  assert.equal(lastFallback.width, 8);
  assert.equal(dv.getBigUint64(accPCOff, true), 0x401000n, 'load miss must sink SnapshotAccessPC');
  assert.equal(dv.getBigUint64(doneOff, true), 0x100000007n, 'load miss must sink SnapshotCompleted');

  assert.equal(helpers.WafexFastMemStore32(guestPage + 16n, 0x55n, framePtr, cachePtr, staleTag, 0x402000n, 9n), 0);
  assert.equal(fallbackCalls, 2);
  assert.equal(lastFallback.kind, 'store');
  assert.equal(lastFallback.width, 4);
  assert.equal(dv.getBigUint64(accPCOff, true), 0x402000n, 'store miss must sink SnapshotAccessPC');
  assert.equal(dv.getBigUint64(doneOff, true), 9n, 'store miss must sink SnapshotCompleted');

  assert.equal(vecCaller.st(srcHost, guestPage + 4090n, framePtr, cachePtr, seqReadTag, 0x403000n, 15n), 0);
  assert.equal(dv.getBigUint64(accPCOff, true), 0x403000n, 'vec store miss must sink SnapshotAccessPC');
  assert.equal(dv.getBigUint64(doneOff, true), 15n, 'vec store miss must sink SnapshotCompleted');
  assert.equal(vecCaller.ld(dstHost, guestPage + 4090n, framePtr, cachePtr, seqReadTag, 0x404000n, 16n), 0);
  assert.equal(dv.getBigUint64(accPCOff, true), 0x404000n, 'vec load miss must sink SnapshotAccessPC');
  assert.equal(dv.getBigUint64(doneOff, true), 16n, 'vec load miss must sink SnapshotCompleted');
  const vecMisses = dv.getUint32(0x10400, true);
  assert.equal(vecMisses, 2, `expected 2 v128 fallback misses, got ${vecMisses}`);
  void u8;

  return {
    mode: mem32 ? 'mem32' : 'mem64',
    wasmBytes: bytes.length,
    exports: FASTMEM_HELPER_EXPORTS.length,
    scalarFallbackCalls: fallbackCalls,
    vecFallbackCalls: vecMisses,
  };
}

function makeMockHoistedBlock(mem32) {
  const memFlags = mem32 ? 0x03 : 0x07;
  const enc = (s) => { const b = new TextEncoder().encode(s); return [b.length, ...b]; };
  const types = [
    [0x60, 6, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 2, 0x7e, 0x7f], // 0: Load8..64
    [0x60, 6, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 2, 0x7b, 0x7f], // 1: Load128
    [0x60, 7, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7f], // 2: Store8..64
    [0x60, 7, 0x7e, 0x7b, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7f], // 3: Store128
    [0x60, 4, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7e],                   // 4: ProbeRead/Write
    [0x60, 1, 0x7e, 1, 0x7e],                                     // 5: run(i64) -> i64
  ];
  const helperTypeIdx = [0, 0, 0, 0, 1, 2, 2, 2, 2, 3, 4, 4];
  const imports = FASTMEM_HELPER_EXPORTS.map((n, i) => [
    ...enc('env'), ...enc(n), 0x00, helperTypeIdx[i],
  ]);
  // env.memory MUST be the last import per memoryImports().
  imports.push([...enc('env'), ...enc('memory'), 0x02, memFlags, 16, 64]);
  const uleb = (v) => {
    const out = [];
    do { const b = v & 0x7f; v >>>= 7; out.push(v ? b | 0x80 : b); } while (v);
    return out;
  };
  const sec = (id, payload) => [id, ...uleb(payload.length), ...payload];
  const runBody = [0x00, 0x20, 0x00, 0x0b]; // local.get 0; end
  return new WebAssembly.Module(new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    ...sec(1, [...uleb(types.length), ...types.flat()]),
    ...sec(2, [...uleb(imports.length), ...imports.flat()]),
    ...sec(3, [1, 5]),
    ...sec(7, [1, ...enc('run'), 0x00, 12]),
    ...sec(10, [1, runBody.length, ...runBody]),
  ]));
}

function testInstantiateMemoryBlockHoist(mem32) {
  const memory = mem32
    ? new WebAssembly.Memory({ initial: 16, maximum: 64, shared: true })
    : new WebAssembly.Memory({ address: 'i64', shared: true, initial: 16n, maximum: 64n });
  const v128Bridge = makeV128Bridge(memory, mem32);
  const compiled = makeMockHoistedBlock(mem32);
  const inst = instantiateMemoryBlock(
    compiled,
    memory,
    {
      WafexMemoryLoad: () => 0n,
      WafexMemoryStore: () => {},
      WafexMemoryLoadVector: v128Bridge.ldv,
      WafexMemoryStoreVector: v128Bridge.stv,
    },
    { general: true, hoistFastMem: true, mem32Table32: mem32 },
  );
  assert.equal(inst.exports.run(42n), 42n);
  return { mode: mem32 ? 'mem32' : 'mem64', boundExports: 12, runResult: '42' };
}

function testTailProbeHelper(mem32) {
  const bytes = buildTailProbeWasm({ mem32Table32: mem32, minPages: 32, maxPages: 64 });
  assert(WebAssembly.validate(bytes), `tail probe module failed validate for mem32=${mem32}`);
  const memory = mem32
    ? new WebAssembly.Memory({ initial: 32, maximum: 64, shared: true })
    : new WebAssembly.Memory({ address: 'i64', shared: true, initial: 32n, maximum: 64n });
  const dv = new DataView(memory.buffer);
  const framePtr = 0x1000n;
  const cachePtr = 0x4000n; // 1 MiB + 64 B fits inside 32 pages (2 MiB)
  const epochPtr = 0x2000n;
  const epoch = 0x12n;
  const rip0 = 0x401000n;
  const rip1 = 0x402000n;
  const mul = 0x9e3779b97f4a7c15n;
  const byteOff0 = Number((BigInt.asUintN(64, rip0 * mul) >> 44n) & BigInt(TAIL_PROBE_ABI.TAIL_CACHE_SET_BYTE_MASK));
  const byteOff1 = Number((BigInt.asUintN(64, rip1 * mul) >> 44n) & BigInt(TAIL_PROBE_ABI.TAIL_CACHE_SET_BYTE_MASK));
  dv.setBigUint64(Number(epochPtr), epoch, true);
  dv.setBigUint64(Number(framePtr) + TAIL_PROBE_ABI.TAIL_CACHE_PTR_OFFSET, cachePtr, true);
  dv.setBigUint64(Number(framePtr) + TAIL_PROBE_ABI.TAIL_EPOCH_PTR_OFFSET, epochPtr, true);
  // Populate Way 0 for rip0 (slot=77) and Way 1 for rip1 (slot=88).
  const e0 = Number(cachePtr) + TAIL_PROBE_ABI.TAIL_CACHE_ENTRIES + byteOff0;
  dv.setBigUint64(e0, rip0, true);
  dv.setUint32(e0 + 8, 77, true);
  dv.setUint32(e0 + 12, Number(epoch), true);
  const e1 = Number(cachePtr) + TAIL_PROBE_ABI.TAIL_CACHE_ENTRIES + byteOff1 + TAIL_PROBE_ABI.TAIL_ENTRY_STRIDE;
  dv.setBigUint64(e1, rip1, true);
  dv.setUint32(e1 + 8, 88, true);
  dv.setUint32(e1 + 12, Number(epoch), true);

  let resolves = 0;
  const mod = createTailProbeHelper({
    memory,
    mem32Table32: mem32,
    minPages: 32,
    maxPages: 64,
    resolveTailTarget: () => { resolves += 1; return 999n; },
  });
  const fn = mod[TAIL_PROBE_EXPORT];
  assert.equal(fn(framePtr, rip0), mem32 ? 77 : 77n, 'tail probe way0 hit');
  assert.equal(fn(framePtr, rip1), mem32 ? 88 : 88n, 'tail probe way1 hit');
  assert.equal(resolves, 0, 'tail probe hits must not invoke resolver');
  // Stale epoch forces fallback.
  dv.setBigUint64(Number(epochPtr), epoch + 1n, true);
  assert.equal(fn(framePtr, rip0), mem32 ? 999 : 999n, 'stale epoch must fall back');
  assert.equal(resolves, 1);
  // Null cache ptr forces fallback.
  dv.setBigUint64(Number(framePtr) + TAIL_PROBE_ABI.TAIL_CACHE_PTR_OFFSET, 0n, true);
  assert.equal(fn(framePtr, rip0), mem32 ? 999 : 999n, 'null cache must fall back');
  assert.equal(resolves, 2);

  // WafexLoadMicRefillEpoch checks: unbound, epoch mismatch, low-32==0, match
  const epFn = mod[MIC_REFILL_EPOCH_EXPORT];
  assert.equal(epFn(framePtr), 0n, 'unbound cache must return 0');
  dv.setBigUint64(Number(framePtr) + TAIL_PROBE_ABI.TAIL_CACHE_PTR_OFFSET, cachePtr, true);
  dv.setBigUint64(Number(cachePtr), epoch, true);
  dv.setBigUint64(Number(epochPtr), epoch, true);
  assert.equal(epFn(framePtr), epoch, 'matching epoch must be returned');
  dv.setBigUint64(Number(epochPtr), 0x100000000n, true);
  dv.setBigUint64(Number(cachePtr), 0x100000000n, true);
  assert.equal(epFn(framePtr), 0n, 'cold sentinel low-32==0 must return 0');

  // WafexResolveSmcExit checks: non-SMC short payload, CALL SMC clears flag, InsnLen SMC bumps completed
  const smcFn = mod[SMC_EXIT_EXPORT];
  const fBase = Number(framePtr);
  dv.setBigUint64(fBase + FASTMEM_ABI.ACCESS_PC_OFFSET, 0x501000n, true);
  dv.setBigUint64(fBase + FASTMEM_ABI.COMPLETED_OFFSET, 42n, true);
  dv.setUint8(fBase + FASTMEM_ABI.FAULT_FLAG_OFFSET, 1);
  dv.setUint8(fBase + 1811, 0x00);
  dv.setUint16(fBase + 1812, 0x0000, true);
  assert.equal(smcFn(framePtr, 0x13n), 0x501000n, 'non-SMC short payload returns AccessPC');
  assert.equal(dv.getBigUint64(fBase + FASTMEM_ABI.COMPLETED_OFFSET, true), 42n);
  assert.equal(smcFn(framePtr, 0x600000n), 0n, 'non-SMC full RIP keeps ActiveRIP');
  // SMC CALL (low=0): clears FaultFlag, keeps AccessPC, leaves Completed unchanged
  dv.setUint8(fBase + 1811, 0x53);
  dv.setUint16(fBase + 1812, 0x5802, true);
  assert.equal(smcFn(framePtr, 0x10n), 0x501000n, 'SMC CALL returns AccessPC');
  assert.equal(dv.getUint8(fBase + FASTMEM_ABI.FAULT_FLAG_OFFSET), 0, 'SMC CALL clears FaultFlag');
  assert.equal(dv.getBigUint64(fBase + FASTMEM_ABI.COMPLETED_OFFSET, true), 42n);
  // SMC InsnLen=5 (payload=0x15): bumps Completed to 43, returns AccessPC+5
  assert.equal(smcFn(framePtr, 0x15n), 0x501005n, 'SMC InsnLen returns AccessPC+5');
  assert.equal(dv.getBigUint64(fBase + FASTMEM_ABI.COMPLETED_OFFSET, true), 43n);
  return { mode: mem32 ? 'mem32' : 'mem64', wasmBytes: bytes.length, resolves };
}

function testCompactImportAliases(mem32) {
  const memory = mem32
    ? new WebAssembly.Memory({ initial: 16, maximum: 64, shared: true })
    : new WebAssembly.Memory({ address: 'i64', shared: true, initial: 16n, maximum: 64n });
  const v128Bridge = makeV128Bridge(memory, mem32);
  const enc = (s) => { const b = new TextEncoder().encode(s); return [b.length, ...b]; };
  const uleb = (v) => {
    const out = [];
    do { const b = v & 0x7f; v >>>= 7; out.push(v ? b | 0x80 : b); } while (v);
    return out;
  };
  const sec = (id, payload) => [id, ...uleb(payload.length), ...payload];
  const memFlags = mem32 ? 0x03 : 0x07;
  const makeBlock = (fnNames) => {
    const types = [
      [0x60, 1, 0x7e, 1, 0x7e], // 0: (i64) -> i64
    ];
    const imports = fnNames.map((n) => [...enc('env'), ...enc(n), 0x00, 0]);
    imports.push([...enc('env'), ...enc('memory'), 0x02, memFlags, 16, 64]);
    const runBody = [0x00, 0x20, 0x00, 0x0b];
    return new WebAssembly.Module(new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      ...sec(1, [...uleb(types.length), ...types.flat()]),
      ...sec(2, [...uleb(imports.length), ...imports.flat()]),
      ...sec(3, [1, 0]),
      ...sec(7, [1, ...enc('run'), 0x00, fnNames.length]),
      ...sec(10, [1, runBody.length, ...runBody]),
    ]));
  };
  const runtime = {
    WafexMemoryLoad: () => 0n,
    WafexMemoryStore: () => {},
    WafexMemoryLoadVector: v128Bridge.ldv,
    WafexMemoryStoreVector: v128Bridge.stv,
    WafexResolveTailTarget: () => 0n,
  };
  // Compact names accepted on both fast:false and fast:true
  const compactMod = makeBlock(['me', 'rt']);
  const opts = { general: true, tailChaining: true, hoistFastMem: true, mem32Table32: mem32 };
  assert.equal(instantiateMemoryBlock(compactMod, memory, runtime, opts).exports.run(7n), 7n);
  assert.equal(instantiateMemoryBlock(compactMod, memory, runtime, { ...opts, fast: true }).exports.run(8n), 8n);
  // Canonical long names still accepted (backwards-compatible)
  const longMod = makeBlock(['WafexLoadMicRefillEpoch', 'WafexResolveTailTarget']);
  assert.equal(instantiateMemoryBlock(longMod, memory, runtime, opts).exports.run(9n), 9n);
  // Unknown names (and Object.prototype keys) must be strictly rejected
  for (const bad of ['zz', 'WafexBogus', 'toString', 'constructor']) {
    assert.throws(
      () => instantiateMemoryBlock(makeBlock([bad]), memory, runtime, opts),
      /unexpected memory runtime imports/,
      `import ${bad} must be rejected`,
    );
  }
  assert.equal(Object.keys(COMPACT_IMPORT_TO_CANONICAL).length, 41);
  assert.equal(canonicalImportName('cr'), 'WafexColdRet');
  assert.equal(canonicalImportName('ml'), 'WafexMemoryLoad');
  assert.equal(canonicalImportName('toString'), 'toString');
  return { mode: mem32 ? 'mem32' : 'mem64', compactCount: 41 };
}

function testColdRetHelper(mem32) {
  const memory = mem32
    ? new WebAssembly.Memory({ initial: 48, maximum: 64, shared: true })
    : new WebAssembly.Memory({ address: 'i64', shared: true, initial: 48n, maximum: 64n });
  const table = mem32
    ? new WebAssembly.Table({ element: 'anyfunc', initial: 4 })
    : new WebAssembly.Table({ element: 'anyfunc', address: 'i64', initial: 4n });
  // Target block returning 0x1234n (exercises return_call_indirect through __indirect_function_table)
  const targetMod = new WebAssembly.Module(new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x06, 0x01, 0x60, 0x01, 0x7e, 0x01, 0x7e,
    0x03, 0x02, 0x01, 0x00,
    0x07, 0x05, 0x01, 0x01, 0x74, 0x00, 0x00,
    0x0a, 0x06, 0x01, 0x04, 0x00, 0x42, 0xb4, 0x24, 0x0b, // i64.const 0x1234
  ]));
  const targetFn = new WebAssembly.Instance(targetMod).exports.t;
  table.set(mem32 ? 2 : 2n, targetFn);

  const dv = new DataView(memory.buffer);
  const framePtr = 0x1000n;
  const cachePtr = 0x10000n;
  const epochPtr = 0x20000n;
  const tailCachePtr = 0x100000n;
  const guestStackPage = 0x700000n;
  const hostStackPage = 0x30000n;
  const epoch = 5n;
  const seqReadTag = (epoch << 32n) | 1n;
  const poppedRip = 0x501234n;
  const faultRip = 0x401000n;
  const idx = Number(((guestStackPage >> 7n) ^ (guestStackPage >> 21n)) & BigInt(FASTMEM_ABI.INDEX_MASK));
  dv.setBigUint64(Number(cachePtr) + idx + FASTMEM_ABI.ENTRY_GUEST_PAGE, guestStackPage, true);
  dv.setBigUint64(Number(cachePtr) + idx + FASTMEM_ABI.ENTRY_PERMS, (epoch << 32n) | 1n, true);
  dv.setBigUint64(Number(cachePtr) + idx + FASTMEM_ABI.ENTRY_HOST_DELTA, hostStackPage - guestStackPage, true);
  dv.setBigUint64(Number(hostStackPage) + 0x10, poppedRip, true);

  const fBase = Number(framePtr);
  dv.setBigUint64(fBase + 64, guestStackPage + 0x10n, true); // RSP
  dv.setBigUint64(fBase + 3256, cachePtr, true); // PageCache
  dv.setBigUint64(fBase + 3264, seqReadTag, true); // SeqReadTag
  dv.setUint32(fBase + 4112, 100, true); // Budget
  dv.setUint32(fBase + 1008, 0, true); // NZCV
  dv.setBigUint64(fBase + 3344, tailCachePtr, true); // TailCache
  dv.setBigUint64(fBase + 1920, epochPtr, true); // EpochPtr
  dv.setBigUint64(Number(epochPtr), epoch, true);
  const hashMul = 0x9e3779b97f4a7c15n;
  const setOff = Number(((BigInt.asUintN(64, poppedRip * hashMul)) >> 44n) & BigInt(TAIL_PROBE_ABI.TAIL_CACHE_SET_BYTE_MASK));
  dv.setBigUint64(Number(tailCachePtr) + setOff + TAIL_PROBE_ABI.TAIL_CACHE_ENTRIES, poppedRip, true);
  dv.setBigUint64(Number(tailCachePtr) + setOff + TAIL_PROBE_ABI.TAIL_CACHE_ENTRIES + 8, (epoch << 32n) | 2n, true);

  let nextResolve = 0n;
  const v128Bridge = makeV128Bridge(memory, mem32);
  const fm = createFastMemHelpers({
    memory,
    mem32Table32: mem32,
    minPages: 48,
    maxPages: 64,
    fallbackImports: {
      WafexMemoryLoad: () => { dv.setUint8(fBase + FASTMEM_ABI.FAULT_FLAG_OFFSET, 1); return 0n; },
      WafexMemoryStore: () => {},
      WafexMemoryLoadVector: v128Bridge.ldv,
      WafexMemoryStoreVector: v128Bridge.stv,
    },
  });
  const tp = createTailProbeHelper({
    memory,
    mem32Table32: mem32,
    minPages: 48,
    maxPages: 64,
    resolveTailTarget: () => nextResolve,
  });
  const bytes = buildColdRetWasm({ mem32Table32: mem32, sharedMemory: true, minPages: 48, maxPages: 64 });
  assert.equal(WebAssembly.validate(bytes), true, `ColdRet wasm invalid (${mem32 ? 'mem32' : 'mem64'})`);
  const cr = createColdRetHelper({
    memory,
    table,
    fastMemLoad64: fm.WafexFastMemLoad64,
    tailProbe: tp.WafexTailProbe,
    mem32Table32: mem32,
    minPages: 48,
    maxPages: 64,
  })[COLD_RET_EXPORT];

  // 1. Hit + TailProbe hit -> return_call_indirect into table[2] returning 0x1234n
  assert.equal(cr(framePtr, faultRip, (7n << 33n) | 3n), 0x1234n);
  assert.equal(dv.getBigUint64(fBase + 64, true), guestStackPage + 0x18n);
  assert.equal(dv.getBigUint64(fBase + 24, true), poppedRip);
  assert.equal(dv.getUint32(fBase + 4112, true), 97);

  // 2. Hit + TailProbe miss -> returns Continue (0n)
  dv.setBigUint64(fBase + 64, guestStackPage + 0x10n, true);
  dv.setBigUint64(Number(tailCachePtr) + setOff + TAIL_PROBE_ABI.TAIL_CACHE_ENTRIES, 0n, true);
  nextResolve = 0n;
  assert.equal(cr(framePtr, faultRip, (5n << 33n) | 0n), 0n);
  assert.equal(dv.getUint32(fBase + 4112, true), 97);

  // 3. Fault with normalizeCarry=0 -> stores faultRip, does not flip CF, returns SnapshotTranslationMiss
  dv.setBigUint64(fBase + 64, 0x999000n, true);
  dv.setUint32(fBase + 1008, 0, true);
  dv.setUint8(fBase + FASTMEM_ABI.FAULT_FLAG_OFFSET, 0);
  assert.equal(cr(framePtr, faultRip, (9n << 33n) | 4n), 0x57465801n);
  assert.equal(dv.getBigUint64(fBase + 24, true), faultRip);
  assert.equal(dv.getUint32(fBase + 1008, true), 0);
  assert.equal(dv.getBigUint64(fBase + 64, true), 0x999000n);
  assert.equal(dv.getUint32(fBase + 4112, true), 97);

  // 4. Fault with normalizeCarry=1 -> flips bit 29 of NZCV, returns SnapshotTranslationMiss
  dv.setUint8(fBase + FASTMEM_ABI.FAULT_FLAG_OFFSET, 0);
  assert.equal(cr(framePtr, faultRip, (9n << 33n) | (1n << 32n) | 4n), 0x57465801n);
  assert.equal(dv.getUint32(fBase + 1008, true), 1 << 29);
  return { mode: mem32 ? 'mem32' : 'mem64', wasmBytes: bytes.length };
}

const r64 = runSuite(false);
const r32 = runSuite(true);
const b64 = testInstantiateMemoryBlockHoist(false);
const b32 = testInstantiateMemoryBlockHoist(true);
const t64 = testTailProbeHelper(false);
const t32 = testTailProbeHelper(true);
const c64 = testCompactImportAliases(false);
const c32 = testCompactImportAliases(true);
const cr64 = testColdRetHelper(false);
const cr32 = testColdRetHelper(true);
console.log(JSON.stringify({ status: 'FASTMEM_HELPERS_SMOKE_PASS', results: [r64, r32], hoistBinding: [b64, b32], tailProbe: [t64, t32], compactImports: [c64, c32], coldRet: [cr64, cr32] }, null, 2));
