#!/usr/bin/env node
// SPDX-License-Identifier: MIT
// Real Node/V8 E2E probe for CI-built cir-compiler.wasm verifying:
//   1. Default-OFF baseline (WafexPreRAColdControl(0, 0) == 0).
//   2. Opt-in Pre-RA CIR3 export hit (RA=0, frontend decode=1, magic=="CIR3").
//   3. Opt-in Pre-RA decline -> exact single-block JIT fallback reuse
//      (ZERO second decode: TotalFrontendDecodes stays unchanged!).
//   4. Anti-masquerade (MULTIBLOCK), 1-bit guest byte tamper, and explicit
//      page invalidation (WafexPreRAColdControl(3, pc)) MUST NOT hit reuse.

import assert from "node:assert/strict";
import fs from "node:fs";

const wasmPath = process.argv[2];
if (!wasmPath) {
  console.error("usage: verify-prera-cir-compiler-wasm.mjs <path-to-cir-compiler.wasm>");
  process.exit(2);
}

// Snapshot Request ABI (Source/Tools/SnapshotCompiler/main.cpp):
//   0..7   uint64 pc
//   8..11  uint32 count
//   12..15 uint32 pages
//   16..19 uint32 length
//   20..23 uint32 dispatch
//   24..   uint8  bytes[4096]
const DISPATCH_MODE_EXTERNAL_MM = 0x2;
const FLAG_HOIST_FASTMEM = 0x0400;
const FLAG_MULTIBLOCK = 0x1000;
const FLAG_INLINE_TLB = 0x2000;
const FLAG_SKIP_OPERATIONS = 0x8000;

// WafexPreRAColdControl(op, val):
//   op=0: query enabled (0=OFF, non-zero=ON)
//   op=1: enable/configure mode bits (val=0 disables, val=3 enables Pre-RA + reuse)
//   op=2: reset stats
//   op=3: invalidate cached frontend entries for page/PC `val`
const CTRL_QUERY = 0;
const CTRL_SET_MODE = 1;
const CTRL_RESET_STATS = 2;
const CTRL_INVALIDATE_PC = 3;

// WafexPreRAColdStats(slot) contract:
const STAT_PRERA_HITS = 0;
const STAT_PRERA_DECLINES = 1;
const STAT_TOTAL_RA_RUNS = 2;
const STAT_TOTAL_DECODES = 3;
const STAT_REUSE_STORES = 4;
const STAT_REUSE_HITS = 5;
const STAT_REUSE_REJECTS = 6;
const STAT_REUSE_INVALIDATIONS = 7;

// Verified x86-64 machine code sequences:
//   HIT:     mov %rdi, %rax; add %rsi, %rax; jmp +0x10 (direct rel32 -> 0x40101b)
//   DECLINE: mov %rdi, %rax; add %rsi, %rax; rdtsc; ret (rdtsc declines cold export)
const HIT_CODE = Uint8Array.from([
  0x48, 0x89, 0xf8,
  0x48, 0x01, 0xf0,
  0xe9, 0x10, 0x00, 0x00, 0x00,
]);
const DECLINE_CODE = Uint8Array.from([
  0x48, 0x89, 0xf8,
  0x48, 0x01, 0xf0,
  0x0f, 0x31,
  0xc3,
]);

const BASE_DISPATCH =
  DISPATCH_MODE_EXTERNAL_MM |
  FLAG_HOIST_FASTMEM |
  FLAG_INLINE_TLB |
  FLAG_SKIP_OPERATIONS;

const wasmBytes = fs.readFileSync(wasmPath);
const module = new WebAssembly.Module(wasmBytes);

let currentReq = null;
let lastResult = null;
let lastDecline = null;
let markerCount = 0;
let memRef = null;

function readBytes(ptr, len) {
  return new Uint8Array(memRef.buffer, ptr, len).slice();
}

function readAscii(ptr, len) {
  if (!len) return "";
  return Buffer.from(new Uint8Array(memRef.buffer, ptr, len)).toString("utf8");
}

const wasiImports = {
  args_sizes_get(argcPtr, argvBufSizePtr) {
    const dv = new DataView(memRef.buffer);
    dv.setUint32(argcPtr, 0, true);
    dv.setUint32(argvBufSizePtr, 0, true);
    return 0;
  },
  args_get() { return 0; },
  environ_sizes_get(countPtr, bufSizePtr) {
    const dv = new DataView(memRef.buffer);
    dv.setUint32(countPtr, 0, true);
    dv.setUint32(bufSizePtr, 0, true);
    return 0;
  },
  environ_get() { return 0; },
  fd_write(fd, iovsPtr, iovsLen, nwrittenPtr) {
    const dv = new DataView(memRef.buffer);
    let total = 0;
    for (let i = 0; i < iovsLen; ++i) {
      const ptr = dv.getUint32(iovsPtr + i * 8, true);
      const len = dv.getUint32(iovsPtr + i * 8 + 4, true);
      total += len;
      if (fd === 2 && len > 0) {
        process.stderr.write(readAscii(ptr, len));
      }
    }
    dv.setUint32(nwrittenPtr, total, true);
    return 0;
  },
  fd_close() { return 0; },
  fd_seek(_fd, _off, _whence, newOffPtr) {
    new DataView(memRef.buffer).setBigUint64(newOffPtr, 0n, true);
    return 0;
  },
  fd_fdstat_get(_fd, bufPtr) {
    new Uint8Array(memRef.buffer, bufPtr, 24).fill(0);
    return 0;
  },
  clock_time_get(_id, _prec, outPtr) {
    new DataView(memRef.buffer).setBigUint64(outPtr, 0n, true);
    return 0;
  },
  random_get(bufPtr, bufLen) {
    new Uint8Array(memRef.buffer, bufPtr, bufLen).fill(0x42);
    return 0;
  },
  proc_exit(code) {
    throw new Error(`cir-compiler.wasm called proc_exit(${code})`);
  },
};

const pilotImports = {
  request(reqPtr) {
    assert(currentReq, "pilot.request called without staged request");
    const dv = new DataView(memRef.buffer);
    dv.setBigUint64(reqPtr + 0, BigInt(currentReq.pc), true);
    dv.setUint32(reqPtr + 8, currentReq.count, true);
    dv.setUint32(reqPtr + 12, currentReq.pages, true);
    dv.setUint32(reqPtr + 16, currentReq.bytes.length, true);
    dv.setUint32(reqPtr + 20, currentReq.dispatch, true);
    const dst = new Uint8Array(memRef.buffer, reqPtr + 24, 4096);
    dst.fill(0);
    dst.set(currentReq.bytes, 0);
  },
  result(ptr, len, insns, blocks, ops, reads) {
    lastResult = { bytes: readBytes(ptr, len), insns, blocks, ops, reads };
  },
  decline(reasonPtr, reasonLen, opPtr, opLen) {
    lastDecline = { reason: readAscii(reasonPtr, reasonLen), op: readAscii(opPtr, opLen) };
  },
  marker() { ++markerCount; },
  operation() {},
  batch_request() { throw new Error("unexpected pilot.batch_request"); },
  batch_result() { throw new Error("unexpected pilot.batch_result"); },
};

const imports = {
  wasi_snapshot_preview1: wasiImports,
  pilot: pilotImports,
};
// Supply harmless stubs for any additional import namespace entries only if needed.
for (const imp of WebAssembly.Module.imports(module)) {
  if (!imports[imp.module]) imports[imp.module] = {};
  if (!(imp.name in imports[imp.module])) {
    throw new Error(`Unhandled import ${imp.module}.${imp.name} (${imp.kind})`);
  }
}

const instance = new WebAssembly.Instance(module, imports);
const exp = instance.exports;
memRef = exp.memory;
assert(memRef instanceof WebAssembly.Memory, "cir-compiler.wasm missing memory export");
for (const name of [
  "WafexCompileSnapshot",
  "WafexProbeColdSnapshot",
  "WafexPreRAColdControl",
  "WafexPreRAColdStats",
]) {
  assert.equal(typeof exp[name], "function", `missing required export: ${name}`);
}

const stat = (slot) => Number(exp.WafexPreRAColdStats(slot));
const isWasmMagic = (b) => b.length >= 4 && b[0] === 0x00 && b[1] === 0x61 && b[2] === 0x73 && b[3] === 0x6d;
const isCir3Magic = (b) => b.length >= 4 && b[0] === 0x43 && b[1] === 0x49 && b[2] === 0x52 && b[3] === 0x33;

function stage(pc, bytes, dispatch = BASE_DISPATCH, count = 16) {
  currentReq = { pc, count, pages: 4, bytes, dispatch };
  lastResult = null;
  lastDecline = null;
  markerCount = 0;
}

// 1. Default-OFF baseline check.
assert.equal(exp.WafexPreRAColdControl(CTRL_QUERY, 0), 0, "Pre-RA cold path must default OFF");
exp.WafexPreRAColdControl(CTRL_RESET_STATS, 0);
stage(0x401000n, HIT_CODE);
assert.equal(exp.WafexCompileSnapshot(0), 0, "baseline WafexCompileSnapshot must return 0");
assert(lastResult && isWasmMagic(lastResult.bytes), "baseline must emit valid Wasm");
assert.equal(stat(STAT_PRERA_HITS), 0);
assert.equal(stat(STAT_REUSE_HITS), 0);

// 2. Opt-in Pre-RA Hit (RA=0, frontend decode=1, valid CIR3).
assert.notEqual(exp.WafexPreRAColdControl(CTRL_SET_MODE, 3), 0);
exp.WafexPreRAColdControl(CTRL_RESET_STATS, 0);
stage(0x402000n, HIT_CODE);
assert.equal(exp.WafexProbeColdSnapshot(), 6, "Pre-RA CIR3 hit must return status 6");
assert(lastResult && isCir3Magic(lastResult.bytes), "Pre-RA hit must emit CIR3 bytes");
assert.equal(stat(STAT_PRERA_HITS), 1, "expected PreRAExportHits == 1");
assert.equal(stat(STAT_TOTAL_RA_RUNS), 0, "expected TotalRARuns == 0 on Pre-RA hit");
assert.equal(stat(STAT_TOTAL_DECODES), 1, "expected TotalFrontendDecodes == 1");

// 3. Opt-in Pre-RA Decline -> exact matching-request single-block JIT fallback reuse (ZERO second decode!).
exp.WafexPreRAColdControl(CTRL_RESET_STATS, 0);
stage(0x403000n, DECLINE_CODE);
assert.equal(exp.WafexProbeColdSnapshot(), 7, "declined cold probe must return status 7");
assert(lastDecline && lastDecline.reason.length > 0, "decline must include reason");
assert.equal(stat(STAT_PRERA_DECLINES), 1, "expected PreRAExportDeclines == 1");
assert.equal(stat(STAT_TOTAL_RA_RUNS), 1, "expected TotalRARuns == 1 on decline");
assert.equal(stat(STAT_TOTAL_DECODES), 1, "expected TotalFrontendDecodes == 1 after decline");
assert.equal(stat(STAT_REUSE_STORES), 1, "expected ReuseProducerStores == 1 after decline");

// Immediate exact matching single-block JIT fallback MUST consume cached IR without re-decoding.
stage(0x403000n, DECLINE_CODE);
assert.equal(exp.WafexCompileSnapshot(0), 0, "fallback WafexCompileSnapshot must return 0");
assert(lastResult && isWasmMagic(lastResult.bytes), "fallback must emit valid Wasm");
assert.equal(stat(STAT_REUSE_HITS), 1, "expected ReuseConsumerHits == 1");
assert.equal(stat(STAT_TOTAL_DECODES), 1, "expected TotalFrontendDecodes == 1 (ZERO second decode)");

// 4a. Anti-masquerade: declined single-block probe MUST NOT satisfy MULTIBLOCK request.
exp.WafexPreRAColdControl(CTRL_RESET_STATS, 0);
stage(0x404000n, DECLINE_CODE);
assert.equal(exp.WafexProbeColdSnapshot(), 7);
const rejBeforeMb = stat(STAT_REUSE_REJECTS);
stage(0x404000n, DECLINE_CODE, BASE_DISPATCH | FLAG_MULTIBLOCK);
assert.equal(exp.WafexCompileSnapshot(0), 0);
assert(lastResult && isWasmMagic(lastResult.bytes));
assert.equal(stat(STAT_REUSE_HITS), 0, "single-block probe must not hit MULTIBLOCK");
assert(stat(STAT_REUSE_REJECTS) > rejBeforeMb, "expected ReuseConsumerRejects increment on MULTIBLOCK");

// 4b. 1-bit guest byte tamper MUST NOT hit reuse.
exp.WafexPreRAColdControl(CTRL_RESET_STATS, 0);
stage(0x405000n, DECLINE_CODE);
assert.equal(exp.WafexProbeColdSnapshot(), 7);
const tampered = DECLINE_CODE.slice();
tampered[2] ^= 0x01;
const rejBeforeTamper = stat(STAT_REUSE_REJECTS);
stage(0x405000n, tampered);
assert.equal(exp.WafexCompileSnapshot(0), 0);
assert(lastResult && isWasmMagic(lastResult.bytes));
assert.equal(stat(STAT_REUSE_HITS), 0, "tampered bytes must not hit reuse");
assert(stat(STAT_REUSE_REJECTS) > rejBeforeTamper, "expected ReuseConsumerRejects increment on byte tamper");

// 4c. Explicit invalidation via WafexPreRAColdControl(3, pc) clears cached probe entry.
exp.WafexPreRAColdControl(CTRL_RESET_STATS, 0);
stage(0x406000n, DECLINE_CODE);
assert.equal(exp.WafexProbeColdSnapshot(), 7);
const invBefore = stat(STAT_REUSE_INVALIDATIONS);
exp.WafexPreRAColdControl(CTRL_INVALIDATE_PC, 0x406000);
assert(stat(STAT_REUSE_INVALIDATIONS) > invBefore, "expected ReuseInvalidations increment");
stage(0x406000n, DECLINE_CODE);
assert.equal(exp.WafexCompileSnapshot(0), 0);
assert(lastResult && isWasmMagic(lastResult.bytes));
assert.equal(stat(STAT_REUSE_HITS), 0, "invalidated entry must not hit reuse");

console.log(
  `[PASS] Z3 W406 cir-compiler.wasm Pre-RA & reuse E2E verified (default_off=1 prera_hit_ra0=1 fallback_zero_redecode=1 anti_masquerade=1 tamper_reject=1 invalidate=1)`
);
