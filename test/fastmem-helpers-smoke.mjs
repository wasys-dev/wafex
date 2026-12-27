// SPDX-License-Identifier: MIT
// Live unit test for runtime/fastmem-helpers-wasm.mjs across ALL 12 hoisted
// FastMem helpers on BOTH shared memory64 and shared memory32.
import assert from 'node:assert/strict';
import {
  buildFastMemHelpersWasm,
  createFastMemHelpers,
  FASTMEM_ABI,
  FASTMEM_HELPER_EXPORTS,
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
  // test_st128(srcHost, guestAddr, frame, cache, seq) -> fault:i32
  // Loads v128 from srcHost, calls WafexFastMemStore128(guestAddr, vec, frame, cache, seq)
  const stBody = [
    0x00,
    0x20, 0x01, // guestAddr
    0x20, 0x00, ...wrap, 0xfd, 0x00, 0x00, 0x00, // v128.load srcHost
    0x20, 0x02, 0x20, 0x03, 0x20, 0x04,
    0x10, 0x01, // call WafexFastMemStore128
    0x0b,
  ];
  // test_ld128(dstHost, guestAddr, frame, cache, seq) -> fault:i32
  // Calls WafexFastMemLoad128(guestAddr, frame, cache, seq) -> (v128, i32), stores v128 to dstHost
  const ldBody = [
    0x01, 0x01, 0x7b, // 1 local: v128
    0x20, 0x01, 0x20, 0x02, 0x20, 0x03, 0x20, 0x04,
    0x10, 0x00, // call WafexFastMemLoad128 -> (v128, i32)
    0x20, 0x00, ...wrap, // oops: save fault in temp? Use direct local i32 instead!
    0x0b,
  ];
  // Clean ldBody with 1 i32 local (5) and 1 v128 local (6):
  const ldClean = [
    0x02, 0x01, 0x7f, 0x01, 0x7b,
    0x20, 0x01, 0x20, 0x02, 0x20, 0x03, 0x20, 0x04,
    0x10, 0x00, // (v128, i32)
    0x21, 0x05, // local.set fault
    0x21, 0x06, // local.set vec
    0x20, 0x00, ...wrap, 0x20, 0x06, 0xfd, 0x0b, 0x00, 0x00, // v128.store dstHost, vec
    0x20, 0x05, // return fault
    0x0b,
  ];
  void ldBody;
  const code = [0x02, ldClean.length, ...ldClean, stBody.length, ...stBody];
  const bytes = new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    0x01, 28, 3,
    0x60, 4, 0x7e, 0x7e, 0x7e, 0x7e, 2, 0x7b, 0x7f, // type 0: Load128
    0x60, 5, 0x7e, 0x7b, 0x7e, 0x7e, 0x7e, 1, 0x7f, // type 1: Store128
    0x60, 5, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7f, // type 2: test_ld128 / test_st128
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

  // --- TLB HIT fast paths (fallbackCalls must remain 0) ---
  assert.equal(helpers.WafexFastMemStore8(guestPage + 0n, 0xabn, framePtr, cachePtr, seqReadTag), 0);
  assert.equal(helpers.WafexFastMemStore16(guestPage + 2n, 0xcdefn, framePtr, cachePtr, seqReadTag), 0);
  assert.equal(helpers.WafexFastMemStore32(guestPage + 4n, 0x12345678n, framePtr, cachePtr, seqReadTag), 0);
  assert.equal(helpers.WafexFastMemStore64(guestPage + 8n, 0x0102030405060708n, framePtr, cachePtr, seqReadTag), 0);

  assert.deepEqual(helpers.WafexFastMemLoad8(guestPage + 0n, framePtr, cachePtr, seqReadTag), [0xabn, 0]);
  assert.deepEqual(helpers.WafexFastMemLoad16(guestPage + 2n, framePtr, cachePtr, seqReadTag), [0xcdefn, 0]);
  assert.deepEqual(helpers.WafexFastMemLoad32(guestPage + 4n, framePtr, cachePtr, seqReadTag), [0x12345678n, 0]);
  assert.deepEqual(helpers.WafexFastMemLoad64(guestPage + 8n, framePtr, cachePtr, seqReadTag), [0x0102030405060708n, 0]);

  assert.equal(helpers.WafexFastMemProbeReadSpan(guestPage + 16n, 64n, cachePtr, seqReadTag), hostPage + 16n);
  assert.equal(helpers.WafexFastMemProbeWriteSpan(guestPage + 16n, 64n, cachePtr, seqReadTag), hostPage + 16n);

  // 128-bit Load128 / Store128 hit via tiny Wasm caller (no v128 across JS)
  const vecCaller = makeVec128Caller(memory, helpers, mem32);
  const srcHost = hostPage + 0x100n;
  const dstHost = hostPage + 0x120n;
  [11, 22, 33, 44].forEach((v, i) => dv.setInt32(Number(srcHost) + i * 4, v, true));
  assert.equal(vecCaller.st(srcHost, guestPage + 0x40n, framePtr, cachePtr, seqReadTag), 0);
  assert.equal(vecCaller.ld(dstHost, guestPage + 0x40n, framePtr, cachePtr, seqReadTag), 0);
  assert.deepEqual([0, 1, 2, 3].map((i) => dv.getInt32(Number(dstHost) + i * 4, true)), [11, 22, 33, 44]);
  assert.equal(fallbackCalls, 0, 'TLB hit path must not call fallbackImports');

  // --- TLB MISS / cross-page slow paths (fallbackCalls must increment) ---
  const staleTag = ((epoch - 1n) << 32n) | 1n;
  assert.equal(helpers.WafexFastMemProbeReadSpan(guestPage + 16n, 64n, cachePtr, staleTag), 0n);
  assert.equal(helpers.WafexFastMemProbeWriteSpan(guestPage + 4090n, 16n, cachePtr, seqReadTag), 0n); // cross-page
  const missLoad = helpers.WafexFastMemLoad64(guestPage + 4092n, framePtr, cachePtr, seqReadTag); // cross-page
  assert.equal(missLoad[1], 0);
  assert.equal(BigInt.asUintN(64, missLoad[0]), 0xdeadbeefcafebaben);
  assert.equal(fallbackCalls, 1);
  assert.equal(lastFallback.kind, 'load');
  assert.equal(lastFallback.width, 8);

  assert.equal(helpers.WafexFastMemStore32(guestPage + 16n, 0x55n, framePtr, cachePtr, staleTag), 0);
  assert.equal(fallbackCalls, 2);
  assert.equal(lastFallback.kind, 'store');
  assert.equal(lastFallback.width, 4);

  assert.equal(vecCaller.st(srcHost, guestPage + 4090n, framePtr, cachePtr, seqReadTag), 0);
  assert.equal(vecCaller.ld(dstHost, guestPage + 4090n, framePtr, cachePtr, seqReadTag), 0);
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
    [0x60, 4, 0x7e, 0x7e, 0x7e, 0x7e, 2, 0x7e, 0x7f], // 0: Load8..64
    [0x60, 4, 0x7e, 0x7e, 0x7e, 0x7e, 2, 0x7b, 0x7f], // 1: Load128
    [0x60, 5, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7f], // 2: Store8..64
    [0x60, 5, 0x7e, 0x7b, 0x7e, 0x7e, 0x7e, 1, 0x7f], // 3: Store128
    [0x60, 4, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7e],       // 4: ProbeRead/Write
    [0x60, 1, 0x7e, 1, 0x7e],                         // 5: run(i64) -> i64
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

const r64 = runSuite(false);
const r32 = runSuite(true);
const b64 = testInstantiateMemoryBlockHoist(false);
const b32 = testInstantiateMemoryBlockHoist(true);
console.log(JSON.stringify({ status: 'FASTMEM_HELPERS_SMOKE_PASS', results: [r64, r32], hoistBinding: [b64, b32] }, null, 2));
