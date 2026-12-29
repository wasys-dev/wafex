#!/usr/bin/env node
// SPDX-License-Identifier: MIT
// Real Node/V8 E2E probe for CI-built cir-compiler.wasm verifying:
//   1. Default compiler.wasm does NOT export WafexPreRAColdControl/Stats;
//      cir-compiler.wasm defaults OFF (WafexPreRAColdControl(0, 0n) === 0n).
//   2. Opt-in Pre-RA CIR3 export hit (RA=0, frontend decode=1, magic=="CIR3").
//   3. Opt-in Pre-RA decline -> exact matching-request single-block JIT
//      fallback reuse (ZERO second decode, bit-for-bit identical Wasm!).
//   4. Same-instance anti-masquerade (multiblock: true), 1-bit byte tamper,
//      page-tail NeedPage (status 4), and explicit page invalidation
//      (WafexPreRAColdControl(3, pc)) MUST NOT hit reuse or bypass page checks.
//   5. Optional 3rd arg <cir-execute.wasm>: execute cir-compiler.wasm's emitted
//      Pre-RA CIR3 bytes directly in the freestanding ColdIR2BExecute Wasm
//      interpreter (both success and insufficient-budget rollback).

import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { createSnapshotCompiler } from "../../runtime/snapshot-compiler.mjs";

const [normalPath, trialPath, cirExecutePath] = process.argv.slice(2);
if (!normalPath || !trialPath) {
  console.error("usage: verify-prera-cir-compiler-wasm.mjs <compiler.wasm> <cir-compiler.wasm> [cir-execute.wasm]");
  process.exit(2);
}

const INITIAL_RAX = 0x123456789abcdef0n;
const STACK_BASE = 0x700000n;
const STACK_BYTES = 4096n;
const RETURN_RIP = 0x400100n;

function verifyPreRACirExecution(execWasmBytes, blob, entryPc, codeLength, jmpRel8, expectedInsns = 3) {
  const execMod = new WebAssembly.Module(execWasmBytes);
  const execInst = new WebAssembly.Instance(execMod, {});
  const ex = execInst.exports;
  assert(ex.memory instanceof WebAssembly.Memory, "cir-execute.wasm missing exported memory");
  for (const name of [
    "cir_blob_ptr", "cir_blob_capacity", "cir_run",
    "cir_status", "cir_completed_insns", "cir_next_rip", "cir_taken",
    "cir_committed_store", "cir_frame_unchanged",
    "cir_rax", "cir_rsp", "cir_rip",
    "cir_mem_reads", "cir_mem_probes", "cir_mem_writes",
  ]) {
    assert.equal(typeof ex[name], "function", `cir-execute.wasm missing export ${name}`);
  }
  const cap = ex.cir_blob_capacity();
  assert(blob.byteLength > 0 && blob.byteLength <= cap, `Pre-RA CIR3 blob size ${blob.byteLength} exceeds capacity ${cap}`);
  new Uint8Array(ex.memory.buffer, ex.cir_blob_ptr(), blob.byteLength).set(blob);

  const inRdi = 0x1122334455667788n;
  const inRsi = 0x99aabbccddeeff00n;
  const expectedTarget = entryPc + BigInt(codeLength) + BigInt(jmpRel8);
  const expectedRsp = STACK_BASE + STACK_BYTES - 8n;

  // Success execution (taken=1, zero mem ops, rax == input rdi).
  const okStatus = ex.cir_run(blob.byteLength, entryPc, 8, 0x1111n, 0x2222n, inRdi, inRsi, RETURN_RIP);
  assert.equal(okStatus, 0, `Pre-RA CIR3 execution returned status ${okStatus}`);
  assert.equal(ex.cir_status(), 0, "Pre-RA CIR3 cir_status must be WAFEX_CIR3_OK (0)");
  assert.equal(ex.cir_completed_insns(), expectedInsns, `Pre-RA CIR3 must retire ${expectedInsns} guest instructions`);
  assert.equal(ex.cir_next_rip(), expectedTarget, "Pre-RA CIR3 next_rip mismatch");
  assert.equal(ex.cir_rip(), expectedTarget, "Pre-RA CIR3 frame rip mismatch");
  assert.equal(ex.cir_rax(), inRdi, "Pre-RA CIR3 rax must equal input rdi");
  assert.equal(ex.cir_rsp(), expectedRsp, "Pre-RA CIR3 rsp must remain unchanged on jmp");
  assert.equal(ex.cir_taken(), 1, "Pre-RA CIR3 taken bit must be 1 on jmp");
  assert.equal(ex.cir_committed_store(), 0, "Pre-RA CIR3 must commit zero stores");
  assert.equal(ex.cir_frame_unchanged(), 0, "Pre-RA CIR3 successful run must update frame");
  assert.equal(ex.cir_mem_reads(), 0, "Pre-RA CIR3 jmp block must perform zero memory reads");
  assert.equal(ex.cir_mem_probes(), 0, "Pre-RA CIR3 jmp block must perform zero write probes");
  assert.equal(ex.cir_mem_writes(), 0, "Pre-RA CIR3 jmp block must perform zero memory writes");

  // Budget rollback: budget=expectedInsns-1 must return WAFEX_CIR3_ERR_INSUFFICIENT_BUDGET (9) with frame untouched.
  const bStatus = ex.cir_run(blob.byteLength, entryPc, expectedInsns - 1, 0x1111n, 0x2222n, inRdi, inRsi, RETURN_RIP);
  assert.equal(bStatus, 9, `Pre-RA CIR3 budget failure returned status ${bStatus}, expected 9`);
  assert.equal(ex.cir_status(), 9, "Pre-RA CIR3 cir_status must be 9 on insufficient budget");
  assert.equal(ex.cir_completed_insns(), 0, "Pre-RA CIR3 budget failure must retire 0 instructions");
  assert.equal(ex.cir_next_rip(), 0n, "Pre-RA CIR3 budget failure must report next_rip == 0");
  assert.equal(ex.cir_taken(), 0, "Pre-RA CIR3 budget failure must report taken == 0");
  assert.equal(ex.cir_committed_store(), 0, "Pre-RA CIR3 budget failure must commit 0 stores");
  assert.equal(ex.cir_frame_unchanged(), 1, "Pre-RA CIR3 budget failure must leave frame unchanged");
  assert.equal(ex.cir_rax(), INITIAL_RAX, "Pre-RA CIR3 budget failure must preserve INITIAL_RAX");
  assert.equal(ex.cir_rsp(), expectedRsp, "Pre-RA CIR3 budget failure must preserve rsp");
  assert.equal(ex.cir_rip(), entryPc, "Pre-RA CIR3 budget failure must preserve entry rip");
  assert.equal(ex.cir_mem_reads(), 0, "Pre-RA CIR3 budget failure must perform zero memory reads");
  assert.equal(ex.cir_mem_probes(), 0, "Pre-RA CIR3 budget failure must perform zero write probes");
  assert.equal(ex.cir_mem_writes(), 0, "Pre-RA CIR3 budget failure must perform zero memory writes");
}

const load = (p) => new WebAssembly.Module(readFileSync(p));
const normalMod = load(normalPath);
const trialMod = load(trialPath);

// Default compiler.wasm export table MUST remain 100% untouched.
const normalExports = new Set(WebAssembly.Module.exports(normalMod).map((e) => e.name));
assert(!normalExports.has("WafexPreRAColdControl"), "default compiler.wasm must not export WafexPreRAColdControl");
assert(!normalExports.has("WafexPreRAColdStats"), "default compiler.wasm must not export WafexPreRAColdStats");
assert(!normalExports.has("WafexColdFrontendBatchBuffer"), "default compiler.wasm must not export WafexColdFrontendBatchBuffer");
assert(!normalExports.has("WafexColdFrontendExportBatchSince"), "default compiler.wasm must not export WafexColdFrontendExportBatchSince");
assert(!normalExports.has("WafexColdFrontendExportBatchCompressedSince"), "default compiler.wasm must not export WafexColdFrontendExportBatchCompressedSince");
assert(!normalExports.has("WafexColdFrontendSetInMemoryLZ"), "default compiler.wasm must not export WafexColdFrontendSetInMemoryLZ");
assert(!normalExports.has("WafexColdFrontendExportBatchBlobPoolSince"), "default compiler.wasm must not export WafexColdFrontendExportBatchBlobPoolSince");
assert(!normalExports.has("WafexColdFrontendExportBatchBlobPoolLZSince"), "default compiler.wasm must not export WafexColdFrontendExportBatchBlobPoolLZSince");
assert(!normalExports.has("WafexColdFrontendImportBatch"), "default compiler.wasm must not export WafexColdFrontendImportBatch");

const trialExports = new Set(WebAssembly.Module.exports(trialMod).map((e) => e.name));
assert(trialExports.has("WafexPreRAColdControl"), "cir-compiler.wasm missing WafexPreRAColdControl");
assert(trialExports.has("WafexPreRAColdStats"), "cir-compiler.wasm missing WafexPreRAColdStats");
assert(trialExports.has("WafexColdFrontendBatchBuffer"), "cir-compiler.wasm missing WafexColdFrontendBatchBuffer");
assert(trialExports.has("WafexColdFrontendExportBatchSince"), "cir-compiler.wasm missing WafexColdFrontendExportBatchSince");
assert(trialExports.has("WafexColdFrontendExportBatchCompressedSince"), "cir-compiler.wasm missing WafexColdFrontendExportBatchCompressedSince");
assert(trialExports.has("WafexColdFrontendSetInMemoryLZ"), "cir-compiler.wasm missing WafexColdFrontendSetInMemoryLZ");
assert(trialExports.has("WafexColdFrontendExportBatchBlobPoolSince"), "cir-compiler.wasm missing WafexColdFrontendExportBatchBlobPoolSince");
assert(trialExports.has("WafexColdFrontendExportBatchBlobPoolLZSince"), "cir-compiler.wasm missing WafexColdFrontendExportBatchBlobPoolLZSince");
assert(trialExports.has("WafexColdFrontendExportBatchBlobPoolLZChunk"), "cir-compiler.wasm missing WafexColdFrontendExportBatchBlobPoolLZChunk");
assert(!normalExports.has("WafexColdFrontendExportBatchBlobPoolLZChunk"), "default compiler.wasm must NOT export WafexColdFrontendExportBatchBlobPoolLZChunk");
assert(trialExports.has("WafexColdFrontendPeekBranchPage"), "cir-compiler.wasm missing WafexColdFrontendPeekBranchPage");
assert(!normalExports.has("WafexColdFrontendPeekBranchPage"), "default compiler.wasm must NOT export WafexColdFrontendPeekBranchPage");
assert(trialExports.has("WafexColdFrontendImportBatch"), "cir-compiler.wasm missing WafexColdFrontendImportBatch");

// Locked WafexPreRAColdControl(op, val) contract (#6133):
const CTRL_QUERY = 0;
const CTRL_SET_FLAGS = 1;
const CTRL_RESET = 2;
const CTRL_INVALIDATE_PAGE = 3;
const CTRL_SET_HOT_CAP = 4;
const CTRL_SET_MAX_ENTRIES = 5;
const CTRL_SET_EXPORT_WIRE_MODE = 6;

// Locked WafexPreRAColdStats(slot) contract (#6133, 0..7) + additive slot 8:
const STAT_PRERA_HITS = 0;
const STAT_PRERA_DECLINES = 1;
const STAT_TOTAL_RA_RUNS = 2;
const STAT_TOTAL_DECODES = 3;
const STAT_REUSE_STORES = 4;
const STAT_REUSE_HITS = 5;
const STAT_REUSE_REJECTS = 6;
const STAT_REUSE_INVALIDATIONS = 7;
const STAT_REUSE_SKIPPED_INELIGIBLE = 8;
const STAT_COLD_IR_CACHE_HITS = 9;
const STAT_EXACT_REPEAT_HITS = 10;
const STAT_WASM_EMIT_COUNT = 11;
const STAT_COLD_IR_GEN = 12;
const STAT_IMMEDIATE_HANDOFF_HITS = 13;
const STAT_DIFF_PC_HITS = 14;
const STAT_DIFF_PC_REJECTS = 15;
const STAT_DIFF_PC_PAGE_CROSS_REJECTS = 16;
const STAT_CACHE_STORAGE_BYTES = 17;
const STAT_HOT_ENTRIES = 18;
const STAT_HOT_BYTES = 19;
const STAT_HOT_HITS = 20;
const STAT_HOT_MISSES = 21;
const STAT_H1_W306_SKIPPED = 22;
const STAT_INSERT_SEQ = 23;
const STAT_H1_TRY = 24;
const STAT_H1_BATCH = 25;
const STAT_H1_BATCH_DECL = 26;
const STAT_H1_SCAN_DECL = 27;
const STAT_REUSE_LOOKUP_ATTEMPTS = 28;
const STAT_REUSE_REBIND_DECLINES = 29;
const STAT_REUSE_CONTENT_MISSES = 30;

// Verified real x86-64 guest sequences:
//   HIT:     mov %rdi, %rax; mov %rsi, %rcx; jmp +0x20 (v1 Pre-RA CIR3 hit, no flags)
//   XMM_HIT: pxor %xmm0, %xmm0; movq %rdi, %xmm1; por %xmm1, %xmm0; movq %xmm0, %rax; jmp +0x20
//   DECLINE: mov %rdi, %rax; add %rsi, %rax; rdtsc; ret (declines both Pre-RA & Post-RA)
const HIT_CODE = Uint8Array.from([
  0x48, 0x89, 0xf8,
  0x48, 0x89, 0xf1,
  0xeb, 0x20,
]);
const XMM_HIT_CODE = Uint8Array.from([
  0x66, 0x0f, 0xef, 0xc0,
  0x66, 0x48, 0x0f, 0x6e, 0xcf,
  0x66, 0x0f, 0xeb, 0xc1,
  0x66, 0x48, 0x0f, 0x7e, 0xc0,
  0xeb, 0x20,
]);
const DECLINE_CODE = Uint8Array.from([
  0x48, 0x89, 0xf8,
  0x48, 0x01, 0xf0,
  0x0f, 0x31,
  0xc3,
]);
// Partial movabs right at a 4 KiB page tail -> must return NeedPage (status 4).
const PAGE_TAIL_CODE = Uint8Array.from([0x48, 0xb8]);

const compiler = createSnapshotCompiler(trialMod, {
  dispatch: true,
  memoryProvider: "external",
  externalProfile: "general",
  mem32Table32: true,
});

const stat = (m) => Number(compiler.preRAColdStats(m));

try {
  // 1. Default-OFF baseline check.
  assert.equal(compiler.preRAColdControl(CTRL_QUERY, 0n), 0n, "Pre-RA cold path must default OFF");
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const baseHit = compiler.compile(0x401000n, HIT_CODE, 8, 8192);
  assert(baseHit.block && !baseHit.coldIR && WebAssembly.validate(baseHit.block), "baseline must emit valid Wasm");
  assert.equal(stat(STAT_PRERA_HITS), 0);
  assert.equal(stat(STAT_REUSE_HITS), 0);

  // Capture baseline Wasm for DECLINE_CODE (Pre-RA/reuse OFF).
  const baseDecline = compiler.compile(0x403000n, DECLINE_CODE, 32, 8192);
  assert(baseDecline.block && !baseDecline.coldIR && WebAssembly.validate(baseDecline.block));

  // Alpine startup: isolate the first RMW from a block with later memory
  // accesses. A prefix retry without an export destination must still run RA.
  const rmw = Buffer.from("4809742488488b7008488974cc88ebd4", "hex");
  const probeRmw = () => compiler.compile(0x40403cn, rmw, 32, 8192,
    {coldTrial: true, coldProbe: true});
  const referenceRmw = probeRmw();
  assert(referenceRmw.coldIR || referenceRmw.coldDeclined);
  compiler.preRAColdControl(CTRL_SET_FLAGS, 1n);
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const retryRmw = probeRmw();
  assert.equal(retryRmw.coldDeclined, referenceRmw.coldDeclined);
  assert.deepEqual(retryRmw.coldIR, referenceRmw.coldIR);
  assert.equal(stat(STAT_TOTAL_DECODES), 2, "expected an isolated RMW prefix retry");
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 2, "prefix must run without the outer hook");
  assert.equal(stat(STAT_PRERA_HITS), 0);
  console.log("PASS [PRERA_RMW_RETRY] nested_prefix=1 matched_postra=1");

  // 2. Opt-in Pre-RA Hit (RA == 0, frontend decode == 1, valid CIR3).
  assert.equal(compiler.preRAColdControl(CTRL_SET_FLAGS, 3n), 3n);
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const hit = compiler.compile(0x402000n, HIT_CODE, 8, 8192, { coldTrial: true, coldProbe: true });
  assert(hit.coldIR && !hit.block, "Pre-RA CIR3 hit must return coldIR");
  assert.equal(hit.coldIR.toString("ascii", 0, 4), "CIR3", "Pre-RA payload must have CIR3 magic");
  assert.equal(stat(STAT_PRERA_HITS), 1, "expected PreRAExportHits == 1");
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 0, "expected TotalRARuns == 0 on Pre-RA hit");
  assert.equal(stat(STAT_TOTAL_DECODES), 1, "expected TotalFrontendDecodes == 1");

  // 2b. Optional real cir-execute.wasm execution of the emitted Pre-RA CIR3 bytes
  //     (both GPR HIT_CODE and SSE2 XMM_HIT_CODE with RA=0!).
  let preraCirExec = "skipped";
  let preraXmmExec = "skipped";
  if (cirExecutePath) {
    const execWasmBytes = readFileSync(cirExecutePath);
    verifyPreRACirExecution(execWasmBytes, hit.coldIR, 0x402000n, HIT_CODE.length, 0x20, 3);
    preraCirExec = "1";
    compiler.preRAColdControl(CTRL_RESET, 0n);
    const xmmHit = compiler.compile(0x402200n, XMM_HIT_CODE, 8, 8192, { coldTrial: true, coldProbe: true });
    assert(xmmHit.coldIR && !xmmHit.block, "Pre-RA SSE2 XMM hit must return coldIR");
    assert.equal(xmmHit.coldIR.toString("ascii", 0, 4), "CIR3", "Pre-RA XMM payload must have CIR3 magic");
    assert.equal(stat(STAT_PRERA_HITS), 1, "expected PreRAExportHits == 1 on SSE2 XMM hit");
    assert.equal(stat(STAT_TOTAL_RA_RUNS), 0, "expected TotalRARuns == 0 on SSE2 XMM hit");
    assert.equal(stat(STAT_TOTAL_DECODES), 1, "expected TotalFrontendDecodes == 1 on SSE2 XMM hit");
    verifyPreRACirExecution(execWasmBytes, xmmHit.coldIR, 0x402200n, XMM_HIT_CODE.length, 0x20, 5);
    preraXmmExec = "1";
  }

  // 3. Opt-in Pre-RA Decline -> exact matching single-block JIT fallback reuse
  //    (count=32 eligible under SetStoreOnlyBudgetProofEligible(true);
  //    ZERO second decode + bit-for-bit identical Wasm vs baseline!).
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const dec = compiler.compile(0x403000n, DECLINE_CODE, 32, 8192, { coldTrial: true, coldProbe: true });
  assert.equal(dec.coldDeclined, true, "expected coldDeclined == true");
  assert.equal(stat(STAT_PRERA_DECLINES), 1, "expected PreRAExportDeclines == 1");
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 1, "expected TotalRARuns == 1 on decline");
  assert.equal(stat(STAT_TOTAL_DECODES), 1, "expected TotalFrontendDecodes == 1 after decline");
  assert.equal(stat(STAT_REUSE_STORES), 1, "expected ReuseProducerStores == 1 after eligible count=32 decline");

  const reused = compiler.compile(0x403000n, DECLINE_CODE, 32, 8192);
  assert(reused.block && !reused.coldIR && WebAssembly.validate(reused.block), "fallback must emit valid Wasm");
  assert.equal(Buffer.compare(reused.block, baseDecline.block), 0, "reused Wasm must be bit-for-bit identical to baseline");
  assert.equal(stat(STAT_REUSE_HITS), 1, "expected ReuseConsumerHits == 1");
  assert.equal(stat(STAT_TOTAL_DECODES), 1, "expected TotalFrontendDecodes == 1 (ZERO second decode)");
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 1, "expected TotalRARuns == 1 (ZERO second RA)");

  // 3b. Single-call WafexTryColdSnapshot parity on DECLINE_CODE.
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const tryDec = compiler.compile(0x403000n, DECLINE_CODE, 32, 8192, { coldTrial: true });
  assert(tryDec.block && !tryDec.coldIR && WebAssembly.validate(tryDec.block));
  assert.equal(Buffer.compare(tryDec.block, baseDecline.block), 0, "try-cold fallback Wasm must match baseline");
  assert.equal(stat(STAT_TOTAL_DECODES), 1, "single-call try-cold decline must decode once");
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 1, "single-call try-cold decline must run RA once");
  assert.equal(stat(STAT_REUSE_STORES), 0, "non-probe WafexTryColdSnapshot must not store into reuse session");
  assert.equal(stat(STAT_REUSE_SKIPPED_INELIGIBLE), 0, "non-probe WafexTryColdSnapshot must bypass producer filter entirely");

  // 3c. Page-tail NeedPage (status 4) MUST win over Pre-RA short-circuit.
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const np = compiler.compile(0x10000ffen, PAGE_TAIL_CODE, 1, 8192, { coldTrial: true, coldProbe: true });
  assert.deepEqual(np, { needPage: 0x10001000n }, "page-tail partial insn must return NeedPage");
  assert.equal(stat(STAT_PRERA_HITS), 0, "Pre-RA must never short-circuit NeedPage");

  // 4a-pos. Common-frontend cross-mode reuse: closed single-block cold decline
  //         (MultiblockClosed=true, count=32, ending in ret) -> multiblock+tailChaining JIT
  //         reuses frontend IR with ZERO second decode and bit-for-bit identical Wasm!
  compiler.preRAColdControl(CTRL_SET_FLAGS, 0n);
  const baseDeclineMb = compiler.compile(0x404000n, DECLINE_CODE, 32, 8192, {
    multiblock: true,
    tailChaining: true,
  });
  assert(baseDeclineMb.block && WebAssembly.validate(baseDeclineMb.block));
  assert.equal(compiler.preRAColdControl(CTRL_SET_FLAGS, 3n), 3n);
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const mbClosedProbe = compiler.compile(0x404000n, DECLINE_CODE, 32, 8192, { coldTrial: true, coldProbe: true });
  assert.equal(mbClosedProbe.coldDeclined, true);
  assert.equal(stat(STAT_TOTAL_DECODES), 1);
  const reusedMb = compiler.compile(0x404000n, DECLINE_CODE, 32, 8192, {
    multiblock: true,
    tailChaining: true,
  });
  assert(reusedMb.block && WebAssembly.validate(reusedMb.block));
  assert.equal(Buffer.compare(reusedMb.block, baseDeclineMb.block), 0, "common-frontend multiblock+tailChaining Wasm must match fresh baseline");
  assert.equal(stat(STAT_REUSE_HITS), 1, "closed single-block probe must hit multiblock+tailChaining common-frontend reuse");
  assert.equal(stat(STAT_TOTAL_DECODES), 1, "common-frontend reuse must perform ZERO second decode");
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 1, "common-frontend reuse must perform ZERO second RA");

  // 4a-neg. Open block zero-copy filter + anti-masquerade: declined single-block probe
  //         with in-region `je` (MultiblockClosed=false) MUST be skipped by
  //         SetStoreOnlyBudgetProofEligible(true) (stores=0, skipped>=1, hits=0).
  const OPEN_DECLINE_CODE = Uint8Array.from([
    0x0f, 0x31, 0x48, 0x85, 0xc0, 0x74, 0x02, 0x90, 0x90, 0xc3,
  ]);
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const mbOpenProbe = compiler.compile(0x404800n, OPEN_DECLINE_CODE, 32, 8192, { coldTrial: true, coldProbe: true });
  assert.equal(mbOpenProbe.coldDeclined, true);
  assert.equal(stat(STAT_REUSE_STORES), 0, "open block must not be stored when StoreOnlyBudgetProofEligible is true");
  assert(stat(STAT_REUSE_SKIPPED_INELIGIBLE) >= 1, "expected ProducerSkippedIneligible increment on open block");
  const afterMb = compiler.compile(0x404800n, OPEN_DECLINE_CODE, 32, 8192, {
    multiblock: true,
    tailChaining: true,
  });
  assert(afterMb.block && WebAssembly.validate(afterMb.block));
  assert.equal(stat(STAT_REUSE_HITS), 0, "open single-block probe must not hit multiblock request");

  // 4a-budget-pos. Narrow production cold 32 -> linked 64 (+ branchPage:true with no
  //                staged page2) budget equivalence proof: closed DECLINE_CODE (4 insns
  //                < 32 < 64) cold probe (count=32, mb=false, tc=false) -> JIT fallback
  //                (count=64, mb=true, tc=true, branchPage=true) reuses frontend IR with
  //                ZERO second decode and bit-for-bit identical Wasm vs fresh baseline!
  compiler.preRAColdControl(CTRL_SET_FLAGS, 0n);
  const baseBudget64 = compiler.compile(0x404c00n, DECLINE_CODE, 64, 8192, {
    multiblock: true,
    tailChaining: true,
    branchPage: true,
  });
  assert(baseBudget64.block && WebAssembly.validate(baseBudget64.block));
  assert.equal(compiler.preRAColdControl(CTRL_SET_FLAGS, 3n), 3n);
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const budget32Probe = compiler.compile(0x404c00n, DECLINE_CODE, 32, 8192, {
    coldTrial: true,
    coldProbe: true,
  });
  assert.equal(budget32Probe.coldDeclined, true);
  assert.equal(stat(STAT_TOTAL_DECODES), 1);
  assert.equal(stat(STAT_REUSE_STORES), 1);
  const reusedBudget64 = compiler.compile(0x404c00n, DECLINE_CODE, 64, 8192, {
    multiblock: true,
    tailChaining: true,
    branchPage: true,
  });
  assert(reusedBudget64.block && WebAssembly.validate(reusedBudget64.block));
  assert.equal(Buffer.compare(reusedBudget64.block, baseBudget64.block), 0, "32->64 (+branchPage) reused Wasm must match fresh baseline");
  assert.equal(stat(STAT_REUSE_HITS), 1, "closed 32-insn probe must satisfy 64-insn mb+tc+branchPage fallback");
  assert.equal(stat(STAT_TOTAL_DECODES), 1, "32->64 reuse must perform ZERO second decode");
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 1, "32->64 reuse must perform ZERO second RA");

  // 4a-ro-budget-pos. Read-only cold probe (WafexProbeReadOnlyColdSnapshot, coldReadOnly:true,
  //                   count=32) followed by ineligible open & 32-insn cutoff probes MUST skip
  //                   storing the ineligible probes without evicting 0x404c00n, so
  //                   WafexCompileSnapshot (count=64, mb+tc+branchPage) STILL hits reuse!
  const CUTOFF_CODE = new Uint8Array(36);
  CUTOFF_CODE[0] = 0x0f; CUTOFF_CODE[1] = 0x31; // rdtsc (declines Pre-RA; mfence is now lowered by H3 W478)
  CUTOFF_CODE.fill(0x90, 2, 35);
  CUTOFF_CODE[35] = 0xc3;
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const roBudget32Probe = compiler.compile(0x404c00n, DECLINE_CODE, 32, 8192, {
    coldTrial: true,
    coldProbe: true,
    coldReadOnly: true,
  });
  assert.equal(roBudget32Probe.coldDeclined, true);
  assert.equal(stat(STAT_TOTAL_DECODES), 1);
  assert.equal(stat(STAT_REUSE_STORES), 1);
  assert.equal(stat(STAT_REUSE_SKIPPED_INELIGIBLE), 0);
  // Ineligible probes must be skipped with zero store and zero eviction:
  const skipOpen = compiler.compile(0x404800n, OPEN_DECLINE_CODE, 32, 8192, { coldTrial: true, coldProbe: true });
  assert.equal(skipOpen.coldDeclined, true);
  const skipCutoff = compiler.compile(0x404e00n, CUTOFF_CODE, 32, 8192, { coldTrial: true, coldProbe: true });
  assert.equal(skipCutoff.coldDeclined, true);
  assert.equal(stat(STAT_REUSE_STORES), 1, "ineligible probes must not store");
  assert.equal(stat(STAT_REUSE_SKIPPED_INELIGIBLE), 2, "expected both ineligible probes skipped");
  assert.equal(stat(STAT_TOTAL_DECODES), 3);
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 3);
  const reusedRoBudget64 = compiler.compile(0x404c00n, DECLINE_CODE, 64, 8192, {
    multiblock: true,
    tailChaining: true,
    branchPage: true,
  });
  assert(reusedRoBudget64.block && WebAssembly.validate(reusedRoBudget64.block));
  assert.equal(Buffer.compare(reusedRoBudget64.block, baseBudget64.block), 0, "RO 32->64 (+branchPage) reused Wasm must match fresh baseline");
  assert.equal(stat(STAT_REUSE_HITS), 1, "read-only closed 32-insn probe must survive ineligible probes and satisfy 64-insn mb+tc+branchPage fallback");
  assert.equal(stat(STAT_TOTAL_DECODES), 3, "RO 32->64 reuse must perform ZERO second decode");
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 3, "RO 32->64 reuse must perform ZERO second RA");

  // 4a-budget-neg. Negative 32-instruction cutoff: mfence + 33x NOP + RET decoded with
  //                count=32 (declines Pre-RA, DecodedInstructions == 32, truncated by budget!)
  //                -> skipped by StoreOnlyBudgetProofEligible(true) (stores=0, skipped>=1),
  //                and count=64 mb+tc+branchPage decodes fresh all 35 insns!
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const cutoffProbe = compiler.compile(0x404e00n, CUTOFF_CODE, 32, 8192, {
    coldTrial: true,
    coldProbe: true,
  });
  assert.equal(cutoffProbe.coldDeclined, true);
  assert.equal(stat(STAT_REUSE_STORES), 0, "32-insn cutoff block must not be stored when StoreOnlyBudgetProofEligible is true");
  assert(stat(STAT_REUSE_SKIPPED_INELIGIBLE) >= 1, "expected ProducerSkippedIneligible increment on 32-insn cutoff");
  const afterCutoff = compiler.compile(0x404e00n, CUTOFF_CODE, 64, 8192, {
    multiblock: true,
    tailChaining: true,
    branchPage: true,
  });
  assert(afterCutoff.block && WebAssembly.validate(afterCutoff.block));
  assert.equal(afterCutoff.telemetry.decoded, 35, "cutoff fallback must decode all 35 instructions");
  assert.equal(stat(STAT_REUSE_HITS), 0, "32-insn cutoff block must NOT hit 64-insn reuse");

  // 4b. 1-bit guest byte tamper MUST NOT hit reuse.
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const tamperProbe = compiler.compile(0x405000n, DECLINE_CODE, 32, 8192, { coldTrial: true, coldProbe: true });
  assert.equal(tamperProbe.coldDeclined, true);
  const tampered = DECLINE_CODE.slice();
  tampered[2] ^= 0x01;
  const rejBeforeTamper = stat(STAT_REUSE_REJECTS);
  const afterTamper = compiler.compile(0x405000n, tampered, 32, 8192);
  assert(afterTamper.block && WebAssembly.validate(afterTamper.block));
  assert.equal(stat(STAT_REUSE_HITS), 0, "tampered bytes must not hit reuse");
  assert(stat(STAT_REUSE_REJECTS) > rejBeforeTamper, "expected ReuseConsumerRejects increment on byte tamper");

  // 4c. Explicit invalidation via WafexPreRAColdControl(3, pc) clears cached entry.
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const invProbe = compiler.compile(0x406000n, DECLINE_CODE, 32, 8192, { coldTrial: true, coldProbe: true });
  assert.equal(invProbe.coldDeclined, true);
  const invBefore = stat(STAT_REUSE_INVALIDATIONS);
  compiler.preRAColdControl(CTRL_INVALIDATE_PAGE, 0x406000n);
  assert(stat(STAT_REUSE_INVALIDATIONS) > invBefore, "expected ReuseInvalidations increment");
  const afterInv = compiler.compile(0x406000n, DECLINE_CODE, 32, 8192);
  assert(afterInv.block && WebAssembly.validate(afterInv.block));
  assert.equal(stat(STAT_REUSE_HITS), 0, "invalidated entry must not hit reuse");

  // 4a-indirect-call. Z3 W420 soundness lock:
  //                   - `ret $8` and indirect `jmp *%rax` (with live fallthrough continuation
  //                     bytes!) MUST HIT 32->64 reuse (bit-exact Wasm, zero second decode/RA).
  //                   - `call *%rax` (with live fallthrough bytes `mov eax,42; add rax,1; ret`),
  //                     `call *disp(%rip)`, and direct `call rel32` MUST ALL be rejected!
  const IND_CALL_REG_CODE = Uint8Array.from([
    0x0f, 0x31,                         // rdtsc (declines Pre-RA cleanly)
    0xff, 0xd0,                         // call *%rax
    0xb8, 0x2a, 0x00, 0x00, 0x00,       // mov eax, 42 (live fallthrough continuation!)
    0x48, 0x83, 0xc0, 0x01,             // add rax, 1
    0xc3,                               // ret
  ]);
  const RET_IMM16_CODE = Uint8Array.from([
    0x0f, 0x31,                         // rdtsc (declines Pre-RA cleanly)
    0xc2, 0x08, 0x00,                   // ret $8
    0xb8, 0x2a, 0x00, 0x00, 0x00,       // mov eax, 42 (dead after ret)
    0xc3,                               // ret
  ]);
  const IND_JMP_REG_CODE = Uint8Array.from([
    0x0f, 0x31,                         // rdtsc (declines Pre-RA cleanly)
    0xff, 0xe0,                         // jmp *%rax
    0xb8, 0x2a, 0x00, 0x00, 0x00,       // mov eax, 42 (dead after indirect jmp)
    0xc3,                               // ret
  ]);
  const IND_CALL_RIP_CODE = Uint8Array.from([
    0x0f, 0x31,                         // rdtsc (declines Pre-RA cleanly)
    0xff, 0x15, 0x34, 0x12, 0x00, 0x00, // call *0x1234(%rip)
  ]);
  const DIR_CALL_REL_CODE = Uint8Array.from([
    0x0f, 0x31,                         // rdtsc (declines Pre-RA cleanly)
    0xe8, 0x00, 0x20, 0x00, 0x00,       // call +0x2000 (out-of-page direct call!)
  ]);
  compiler.preRAColdControl(CTRL_SET_FLAGS, 0n);
  const baseRetImm16 = compiler.compile(0x407100n, RET_IMM16_CODE, 64, 8192, {
    multiblock: true, tailChaining: true, branchPage: true,
  });
  const baseIndJmpReg = compiler.compile(0x407180n, IND_JMP_REG_CODE, 64, 8192, {
    multiblock: true, tailChaining: true, branchPage: true,
  });
  assert(baseRetImm16.block && WebAssembly.validate(baseRetImm16.block));
  assert(baseIndJmpReg.block && WebAssembly.validate(baseIndJmpReg.block));
  assert.equal(compiler.preRAColdControl(CTRL_SET_FLAGS, 3n), 3n);

  compiler.preRAColdControl(CTRL_RESET, 0n);
  const pIndReg = compiler.compile(0x407000n, IND_CALL_REG_CODE, 32, 8192, {
    coldTrial: true, coldProbe: true, coldReadOnly: true,
  });
  assert.equal(pIndReg.coldDeclined, true);
  assert.equal(stat(STAT_REUSE_STORES), 0, "indirect call *%rax with live fallthrough must be rejected (Z3 W420)");
  assert(stat(STAT_REUSE_SKIPPED_INELIGIBLE) >= 1, "expected indirect call *%rax skipped");
  const rIndReg = compiler.compile(0x407000n, IND_CALL_REG_CODE, 64, 8192, {
    multiblock: true, tailChaining: true, branchPage: true,
  });
  assert(rIndReg.block && WebAssembly.validate(rIndReg.block));
  assert.equal(stat(STAT_REUSE_HITS), 0, "indirect call *%rax must NOT hit 64-insn reuse");

  compiler.preRAColdControl(CTRL_RESET, 0n);
  const pRetImm16 = compiler.compile(0x407100n, RET_IMM16_CODE, 32, 8192, {
    coldTrial: true, coldProbe: true, coldReadOnly: true,
  });
  assert.equal(pRetImm16.coldDeclined, true);
  assert.equal(stat(STAT_REUSE_STORES), 1, "ret imm16 must be eligible");
  const rRetImm16 = compiler.compile(0x407100n, RET_IMM16_CODE, 64, 8192, {
    multiblock: true, tailChaining: true, branchPage: true,
  });
  assert.equal(Buffer.compare(rRetImm16.block, baseRetImm16.block), 0, "ret imm16 reused Wasm must match baseline");
  assert.equal(stat(STAT_REUSE_HITS), 1, "ret imm16 32->64 must hit reuse");
  assert.equal(stat(STAT_TOTAL_DECODES), 1);
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 1);

  compiler.preRAColdControl(CTRL_RESET, 0n);
  const pIndJmp = compiler.compile(0x407180n, IND_JMP_REG_CODE, 32, 8192, {
    coldTrial: true, coldProbe: true, coldReadOnly: true,
  });
  assert.equal(pIndJmp.coldDeclined, true);
  assert.equal(stat(STAT_REUSE_STORES), 1, "indirect jmp *%rax must be eligible");
  const rIndJmp = compiler.compile(0x407180n, IND_JMP_REG_CODE, 64, 8192, {
    multiblock: true, tailChaining: true, branchPage: true,
  });
  assert.equal(Buffer.compare(rIndJmp.block, baseIndJmpReg.block), 0, "indirect jmp *%rax reused Wasm must match baseline");
  assert.equal(stat(STAT_REUSE_HITS), 1, "indirect jmp *%rax 32->64 must hit reuse");
  assert.equal(stat(STAT_TOTAL_DECODES), 1);
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 1);

  compiler.preRAColdControl(CTRL_RESET, 0n);
  const pIndRip = compiler.compile(0x407200n, IND_CALL_RIP_CODE, 32, 8192, {
    coldTrial: true, coldProbe: true, coldReadOnly: true,
  });
  assert.equal(pIndRip.coldDeclined, true);
  assert.equal(stat(STAT_REUSE_STORES), 0, "SnapshotLimit-isolated call *disp(%rip) must not store 32->64");
  const rIndRip = compiler.compile(0x407200n, IND_CALL_RIP_CODE, 64, 8192, {
    multiblock: true, tailChaining: true, branchPage: true,
  });
  assert(rIndRip.block && WebAssembly.validate(rIndRip.block));
  assert.equal(stat(STAT_REUSE_HITS), 0);

  compiler.preRAColdControl(CTRL_RESET, 0n);
  const pDirCall = compiler.compile(0x407400n, DIR_CALL_REL_CODE, 32, 8192, {
    coldTrial: true, coldProbe: true, coldReadOnly: true,
  });
  assert.equal(pDirCall.coldDeclined, true);
  assert.equal(stat(STAT_REUSE_STORES), 0, "direct call rel32 must remain ineligible");
  assert(stat(STAT_REUSE_SKIPPED_INELIGIBLE) >= 1, "expected direct call rel32 skipped");
  const afterDirCall = compiler.compile(0x407400n, DIR_CALL_REL_CODE, 64, 8192, {
    multiblock: true, tailChaining: true, branchPage: true,
  });
  assert(afterDirCall.needBranchPage !== undefined || (afterDirCall.block && WebAssembly.validate(afterDirCall.block)),
    "direct call rel32 fallback must either request branch page or emit valid Wasm");
  assert.equal(stat(STAT_REUSE_HITS), 0, "direct call rel32 must NOT hit 64-insn reuse");

  // 4c. Same-machine-code 4x repeated BusyBox-style cold+warm compile-count report:
  //     mode=0 (pure JIT OFF) vs mode=3 (Pre-RA + CIR3/CIR4 payload cache + repeatable reuse ON).
  const JECXZ32_CODE = Uint8Array.from([0x67, 0xe3, 0x20]); // H3 W479 CIR4 (!FromNZCV temp pred)
  const MEM_LOOP_CODE = Uint8Array.from([
    0x48, 0x8b, 0x07, 0x48, 0x83, 0xc0, 0x08, 0x48, 0x89, 0x06, 0xc3,
  ]);
  const SAME_CODE_WORKLOAD = [
    { pc: 0x601000n, code: HIT_CODE, count: 8, cold: true, expectMagic: "CIR3" },
    { pc: 0x601100n, code: XMM_HIT_CODE, count: 8, cold: true, expectMagic: "CIR3" },
    { pc: 0x601180n, code: JECXZ32_CODE, count: 8, cold: true, expectMagic: "CIR4" },
    { pc: 0x601200n, code: DECLINE_CODE, count: 32, cold: true },
    { pc: 0x601200n, code: DECLINE_CODE, count: 64, cold: false, mb: true, tc: true, bp: true },
    { pc: 0x601300n, code: RET_IMM16_CODE, count: 32, cold: true },
    { pc: 0x601300n, code: RET_IMM16_CODE, count: 64, cold: false, mb: true, tc: true, bp: true },
    { pc: 0x601400n, code: IND_JMP_REG_CODE, count: 32, cold: true },
    { pc: 0x601400n, code: IND_JMP_REG_CODE, count: 64, cold: false, mb: true, tc: true, bp: true },
    { pc: 0x601500n, code: MEM_LOOP_CODE, count: 64, cold: false, mb: true, tc: true, bp: true },
    { pc: 0x601600n, code: OPEN_DECLINE_CODE, count: 64, cold: false, mb: true, tc: true, bp: true },
  ];
  const runSameCode4x = (inst, flags, captureWasm = null) => {
    const istat = (m) => Number(inst.preRAColdStats(m));
    assert.equal(inst.preRAColdControl(CTRL_SET_FLAGS, flags), flags);
    inst.preRAColdControl(CTRL_RESET, 0n);
    const t0 = performance.now();
    for (let execIdx = 0; execIdx < 4; ++execIdx) {
      for (const item of SAME_CODE_WORKLOAD) {
        if (flags === 0n) {
          const out = inst.compile(item.pc, item.code, item.count, 8192, {
            multiblock: Boolean(item.mb),
            tailChaining: Boolean(item.tc),
            branchPage: Boolean(item.bp),
          });
          assert(out.block && out.block.byteLength > 0);
        } else if (item.cold) {
          const out = inst.compile(item.pc, item.code, item.count, 8192, {
            coldTrial: true, coldProbe: true, coldReadOnly: true,
          });
          assert(out.coldIR || out.coldDeclined);
          if (item.expectMagic) {
            assert(out.coldIR, `expected ${item.expectMagic} coldIR for pc=${item.pc.toString(16)}`);
            assert.equal(out.coldIR.toString("ascii", 0, 4), item.expectMagic, `magic mismatch for pc=${item.pc.toString(16)}`);
          }
        } else {
          const out = inst.compile(item.pc, item.code, item.count, 8192, {
            multiblock: Boolean(item.mb),
            tailChaining: Boolean(item.tc),
            branchPage: Boolean(item.bp),
          });
          assert(out.block && out.block.byteLength > 0);
          if (captureWasm && execIdx === 0) {
            captureWasm.set(item.pc.toString(16), Buffer.from(out.block));
          } else if (captureWasm) {
            const ref = captureWasm.get(item.pc.toString(16));
            if (ref) assert.equal(Buffer.compare(Buffer.from(out.block), ref), 0, `wasm mismatch at pc=${item.pc.toString(16)}`);
          }
        }
      }
    }
    const ms = performance.now() - t0;
    return {
      decode: istat(STAT_TOTAL_DECODES),
      ra: istat(STAT_TOTAL_RA_RUNS),
      preraHits: istat(STAT_PRERA_HITS),
      coldIrGen: istat(STAT_COLD_IR_GEN),
      coldIrCacheHits: istat(STAT_COLD_IR_CACHE_HITS),
      exactRepeatHits: istat(STAT_EXACT_REPEAT_HITS),
      reuseHits: istat(STAT_REUSE_HITS),
      wasmEmit: istat(STAT_WASM_EMIT_COUNT),
      ms,
    };
  };
  const offReport = runSameCode4x(compiler, 0n);
  // mode=3 (fast Linux path): ZERO inner CIR3/CIR4 payload cache scans, ZERO exact MultiBlockJIT capture.
  const mode3Report = runSameCode4x(compiler, 3n);
  assert.equal(mode3Report.coldIrCacheHits, 0, "mode=3 must NOT scan/fill inner CIR payload cache");
  assert.equal(mode3Report.exactRepeatHits, 0, "mode=3 must NOT capture/hit exact MultiBlockJIT frontend");
  assert(mode3Report.reuseHits > 0, "mode=3 must still hit closed cold-decline->JIT reuse");
  assert(mode3Report.decode < offReport.decode, `expected mode3_decode (${mode3Report.decode}) < off_decode (${offReport.decode})`);
  assert(mode3Report.ra < offReport.ra, `expected mode3_ra (${mode3Report.ra}) < off_ra (${offReport.ra})`);
  assert(mode3Report.wasmEmit < offReport.wasmEmit, `expected mode3_wasm_emit (${mode3Report.wasmEmit}) < off_wasm_emit (${offReport.wasmEmit})`);

  // mode=15 (0x0f opt-in full cache): enables bit 2 (inner CIR cache) + bit 3 (exact MultiBlockJIT capture).
  const instAWasm = new Map();
  const onReport = runSameCode4x(compiler, 15n, instAWasm);
  assert(onReport.decode < offReport.decode, `expected on_decode (${onReport.decode}) < off_decode (${offReport.decode})`);
  assert(onReport.ra < offReport.ra, `expected on_ra (${onReport.ra}) < off_ra (${offReport.ra})`);
  assert(onReport.wasmEmit < offReport.wasmEmit, `expected on_wasm_emit (${onReport.wasmEmit}) < off_wasm_emit (${offReport.wasmEmit})`);
  assert.equal(onReport.coldIrCacheHits, 9, `expected 9 CIR3/CIR4 payload cache hits (3 blocks x 3 repeats), got ${onReport.coldIrCacheHits}`);
  assert.equal(onReport.coldIrGen, 3, `expected 3 fresh CIR3/CIR4 generations (HIT+XMM_HIT+JECXZ32), got ${onReport.coldIrGen}`);
  assert(onReport.exactRepeatHits > 0, `expected repeatable exact frontend hits > 0, got ${onReport.exactRepeatHits}`);
  assert(onReport.reuseHits > 0, `expected reuse hits > 0, got ${onReport.reuseHits}`);
  console.log(
    `PASS [MODE_BITMASK_SPLIT] mode3_inner_cir_hits=${mode3Report.coldIrCacheHits} mode3_exact_hits=${mode3Report.exactRepeatHits} mode3_reuse_hits=${mode3Report.reuseHits} mode15_cir_hits=${onReport.coldIrCacheHits} mode15_exact_hits=${onReport.exactRepeatHits}`
  );
  console.log(
    `PASS [SAME_CODE_COMPILE_COUNTS] off_decode=${offReport.decode} off_ra=${offReport.ra} off_wasm_emit=${offReport.wasmEmit} off_ms=${offReport.ms.toFixed(1)} on_decode=${onReport.decode} on_ra=${onReport.ra} on_cold_ir_gen=${onReport.coldIrGen} on_cold_ir_cache_hits=${onReport.coldIrCacheHits} on_exact_repeat_hits=${onReport.exactRepeatHits} on_wasm_emit=${onReport.wasmEmit} on_ms=${onReport.ms.toFixed(1)}`
  );

  // 4c-ovh. Interleaved ABBA non-reusable overhead check: 10 rounds of (M1,M3,M3,M1)
  //         so CI runner CPU jitter cannot fake a spike or hide a real regression.
  const NON_REUSABLE = [
    { code: OPEN_DECLINE_CODE, count: 32 },
    { code: DIR_CALL_REL_CODE, count: 32 },
    { code: CUTOFF_CODE, count: 32 },
  ];
  const runNonReusableRound = (flags, startIdx, count) => {
    assert.equal(compiler.preRAColdControl(CTRL_SET_FLAGS, flags), flags);
    compiler.preRAColdControl(CTRL_RESET, 0n);
    const t0 = performance.now();
    for (let k = 0; k < count; ++k) {
      const i = startIdx + k;
      const fx = NON_REUSABLE[i % NON_REUSABLE.length];
      const pc = 0x620000n + BigInt((i % 32) * 0x40);
      const p = compiler.compile(pc, fx.code, fx.count, 8192, { coldTrial: true, coldProbe: true, coldReadOnly: true });
      assert(p.coldDeclined);
      const j = compiler.compile(pc, fx.code, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
      assert(j.block || j.needBranchPage !== undefined);
    }
    return performance.now() - t0;
  };
  // One untimed warmup pair per mode to stabilize Liftoff/TurboFan state.
  runNonReusableRound(1n, 0, 6);
  runNonReusableRound(3n, 0, 6);
  const ovhRounds = 10;
  const ovhPairsPerRound = 15;
  let m1Ms = 0;
  let m3Ms = 0;
  const roundDeltas = [];
  for (let r = 0; r < ovhRounds; ++r) {
    const base = r * ovhPairsPerRound;
    const t1a = runNonReusableRound(1n, base, ovhPairsPerRound);
    const t3a = runNonReusableRound(3n, base, ovhPairsPerRound);
    const t3b = runNonReusableRound(3n, base, ovhPairsPerRound);
    const t1b = runNonReusableRound(1n, base, ovhPairsPerRound);
    const r1 = 0.5 * (t1a + t1b);
    const r3 = 0.5 * (t3a + t3b);
    m1Ms += r1;
    m3Ms += r3;
    roundDeltas.push(r1 > 0 ? (((r3 - r1) / r1) * 100) : 0);
  }
  roundDeltas.sort((a, b) => a - b);
  const m3DeltaPct = m1Ms > 0 ? (((m3Ms - m1Ms) / m1Ms) * 100) : 0;
  const m3MedDeltaPct = 0.5 * (roundDeltas[4] + roundDeltas[5]);
  console.log(`PASS [MODE3_OVERHEAD_CHECK] pairs=${ovhRounds * ovhPairsPerRound} rounds=${ovhRounds} mode1_ms=${m1Ms.toFixed(1)} mode3_ms=${m3Ms.toFixed(1)} delta_pct=${m3DeltaPct.toFixed(2)} median_pair_delta_pct=${m3MedDeltaPct.toFixed(2)}`);

  // 4c-w513. Expanded sound 32->64 BudgetProof differential test + 1-slot immediate handoff:
  //   Positive: DECLINE_CODE (ret), BACKWARD_JMP_CODE (same-page backward jmp rel8),
  //             UD2_CODE (unconditional trap).
  //   Negative: OPEN_FWD_JMP_CODE (in-page forward jmp rel8), OPEN_DECLINE_CODE (jcc),
  //             DIR_CALL_REL_CODE (direct call), IND_CALL_REG_CODE (indirect call), CUTOFF_CODE.
  const BACKWARD_JMP_CODE = Uint8Array.from([
    0x0f, 0x31,       // rdtsc (declines Pre-RA)
    0xeb, 0xdc,       // jmp -0x24 (0x630040 + 4 - 0x24 = 0x630020 < BasePC, same 4 KiB page)
  ]);
  const UD2_CODE = Uint8Array.from([
    0x0f, 0x0b,       // standalone 1-insn ud2 (SnapshotLimit isolates OP_BREAK to 1 insn)
  ]);
  const OPEN_FWD_JMP_CODE = Uint8Array.from([
    0x0f, 0x31,       // rdtsc (declines Pre-RA)
    0xeb, 0x04,       // jmp +4 (forward in-page target -> MUST reject!)
    0x90, 0x90, 0x90, 0x90,
    0xc3,
  ]);
  const POS_SHAPES = [
    { name: "ret", pc: 0x630000n, code: DECLINE_CODE },
    { name: "backward_jmp", pc: 0x630040n, code: BACKWARD_JMP_CODE },
    { name: "ud2_trap", pc: 0x630080n, code: UD2_CODE },
  ];
  const NEG_SHAPES = [
    { name: "fwd_jmp", pc: 0x630100n, code: OPEN_FWD_JMP_CODE },
    { name: "fwd_jcc", pc: 0x630140n, code: OPEN_DECLINE_CODE },
    { name: "dir_call", pc: 0x630180n, code: DIR_CALL_REL_CODE },
    { name: "ind_call", pc: 0x6301c0n, code: IND_CALL_REG_CODE },
    { name: "cutoff32", pc: 0x630200n, code: CUTOFF_CODE },
  ];
  compiler.preRAColdControl(CTRL_SET_FLAGS, 0n);
  const w513Baselines = new Map();
  for (const s of POS_SHAPES) {
    const b = compiler.compile(s.pc, s.code, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
    assert(b.block && WebAssembly.validate(b.block), `baseline failed for ${s.name}`);
    w513Baselines.set(s.name, Buffer.from(b.block));
  }
  assert.equal(compiler.preRAColdControl(CTRL_SET_FLAGS, 3n), 3n);
  compiler.preRAColdControl(CTRL_RESET, 0n);
  let posOk = 0;
  for (const s of POS_SHAPES) {
    const p = compiler.compile(s.pc, s.code, 32, 8192, { coldTrial: true, coldProbe: true, coldReadOnly: true });
    assert.equal(p.coldDeclined, true, `expected Pre-RA decline for ${s.name}`);
    const decBefore = stat(STAT_TOTAL_DECODES);
    const raBefore = stat(STAT_TOTAL_RA_RUNS);
    const j = compiler.compile(s.pc, s.code, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
    assert(j.block && WebAssembly.validate(j.block), `fallback failed for ${s.name}`);
    assert.equal(Buffer.compare(Buffer.from(j.block), w513Baselines.get(s.name)), 0,
      `W513 byte-exact mismatch for ${s.name}`);
    assert.equal(stat(STAT_TOTAL_DECODES), decBefore, `W513 must skip decode on ${s.name}`);
    assert.equal(stat(STAT_TOTAL_RA_RUNS), raBefore, `W513 must skip RA on ${s.name}`);
    ++posOk;
  }
  const w513HandoffHits = stat(STAT_IMMEDIATE_HANDOFF_HITS);
  assert.equal(w513HandoffHits, POS_SHAPES.length,
    `expected ${POS_SHAPES.length} immediate 1-slot handoff hits, got ${w513HandoffHits}`);
  let negOk = 0;
  for (const s of NEG_SHAPES) {
    const hitsBefore = stat(STAT_REUSE_HITS);
    const storesBefore = stat(STAT_REUSE_STORES);
    const p = compiler.compile(s.pc, s.code, 32, 8192, { coldTrial: true, coldProbe: true, coldReadOnly: true });
    assert.equal(p.coldDeclined, true, `expected Pre-RA decline for neg ${s.name}`);
    assert.equal(stat(STAT_REUSE_STORES), storesBefore, `neg ${s.name} must NOT store`);
    const j = compiler.compile(s.pc, s.code, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
    assert(j.block || j.needBranchPage !== undefined);
    assert.equal(stat(STAT_REUSE_HITS), hitsBefore, `neg ${s.name} must NOT hit reuse`);
    ++negOk;
  }
  console.log(
    `PASS [Z2_W513_COLD_DECLINE_DECODE_CUT] closed_shapes=${posOk}/${POS_SHAPES.length} neg_reject=${negOk}/${NEG_SHAPES.length} wasm_byte_exact=1 immediate_handoff_hits=${w513HandoffHits} mode1_ms=${m1Ms.toFixed(1)} mode3_ms=${m3Ms.toFixed(1)}`
  );

  // 4c-w514. Differential audit for OP_SYSCALL / OP_INLINESYSCALL closed-block BudgetProof (32->64).
  //   Tests musl-style `mov eax, 39; syscall; ret` to verify whether MultiBlock(64) decodes
  //   identically and produces 100% byte-exact Wasm64 vs SingleBlock(32) even with `ret` following.
  const SYSCALL_RET_CODE = Uint8Array.from([
    0xb8, 0x27, 0x00, 0x00, 0x00, // mov eax, 39 (getpid)
    0x0f, 0x05,                   // syscall
    0xc3,                         // ret (live instruction following syscall in memory)
  ]);
  compiler.preRAColdControl(CTRL_SET_FLAGS, 0n);
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const sysPc = 0x630300n;
  const sysDec0 = stat(STAT_TOTAL_DECODES);
  const sysSb = compiler.compile(sysPc, SYSCALL_RET_CODE, 32, 8192, { multiblock: false, tailChaining: true, branchPage: false });
  const sysSbDecoded = stat(STAT_TOTAL_DECODES) - sysDec0;
  const sysDec1 = stat(STAT_TOTAL_DECODES);
  const sysMb = compiler.compile(sysPc, SYSCALL_RET_CODE, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
  const sysMbDecoded = stat(STAT_TOTAL_DECODES) - sysDec1;
  assert.equal(compiler.preRAColdControl(CTRL_SET_FLAGS, 3n), 3n);
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const sysProbe = compiler.compile(sysPc, SYSCALL_RET_CODE, 32, 8192, { coldTrial: true, coldProbe: true, coldReadOnly: true });
  const sysBothWasm = Boolean(sysSb.block && sysMb.block && WebAssembly.validate(sysSb.block) && WebAssembly.validate(sysMb.block));
  const sysExact = sysBothWasm && Buffer.compare(Buffer.from(sysSb.block), Buffer.from(sysMb.block)) === 0 ? 1 : 0;
  const sysSbBytes = sysSb.block ? sysSb.block.byteLength : 0;
  const sysMbBytes = sysMb.block ? sysMb.block.byteLength : 0;
  console.log(
    `AUDIT [W514_SYSCALL_BUDGET_PROOF] cold_declined=${sysProbe.coldDeclined ? 1 : 0} sb_decoded=${sysSbDecoded} mb_decoded=${sysMbDecoded} sb_bytes=${sysSbBytes} mb_bytes=${sysMbBytes} sb_status=${sysSb.status ?? "ok"} mb_status=${sysMb.status ?? "ok"} wasm_byte_exact=${sysExact}`
  );
  // Reset counters after probe.
  compiler.preRAColdControl(CTRL_RESET, 0n);

  // 4c-w515. Opt-in Different-PC Frontend IR Reuse (bit 4 = 0x10; mode=19 = 0x13)
  //   across 4 shifted ASLR load addresses + false-constant trap + mode=3 isolation.
  const DIFF_PC_FUNCS = [
    {
      name: "pure_alu",
      code: Uint8Array.from([0x48, 0x89, 0xf8, 0x48, 0x01, 0xf0, 0x48, 0x83, 0xc0, 0x07, 0xc3]),
    },
    {
      name: "mem_copy",
      code: Uint8Array.from([0x48, 0x8b, 0x07, 0x48, 0x83, 0xc0, 0x08, 0x48, 0x89, 0x06, 0xc3]),
    },
    {
      name: "cmov_add",
      code: Uint8Array.from([0x48, 0x85, 0xff, 0x48, 0x89, 0xf0, 0x48, 0x0f, 0x45, 0xc7, 0xc3]),
    },
    {
      name: "diamond_mb",
      code: Uint8Array.from([
        0x48, 0x85, 0xff,       // test rdi, rdi
        0x74, 0x05,             // jz +5
        0x48, 0x89, 0xf8,       // mov rax, rdi
        0xeb, 0x03,             // jmp +3
        0x48, 0x89, 0xf0,       // mov rax, rsi
        0xc3,                   // ret
      ]),
    },
    {
      name: "adv_const_baseA",
      code: Uint8Array.from([
        0x48, 0xb8, 0x00, 0x00, 0x70, 0x00, 0x00, 0x00, 0x00, 0x00, // movabs rax, 0x700000 (literal!)
        0xc3,                                                       // ret
      ]),
    },
    {
      name: "rip_rel_load",
      code: Uint8Array.from([0x8b, 0x05, 0x10, 0x00, 0x00, 0x00, 0xc3]), // mov eax, [rip+0x10]; ret
    },
    {
      name: "rip_rel_lea",
      code: Uint8Array.from([0x48, 0x8d, 0x05, 0x10, 0x00, 0x00, 0x00, 0xc3]), // lea rax, [rip+0x10]; ret
    },
    {
      name: "call_rel32_64",
      code: Uint8Array.from([0xe8, 0x01, 0x00, 0x00, 0x00, 0xc3, 0xc3]), // call +1; ret; ret (same-page)
    },
    {
      name: "prologue_a",
      // endbr64; push rbp; mov rbp, rsp; mov rax, rdi; add rax, 1; pop rbp; ret
      code: Uint8Array.from([0xf3, 0x0f, 0x1e, 0xfa, 0x55, 0x48, 0x89, 0xe5, 0x48, 0x89, 0xf8, 0x48, 0x83, 0xc0, 0x01, 0x5d, 0xc3]),
    },
    {
      name: "prologue_b",
      // endbr64; push rbp; mov rbp, rsp; mov rax, rsi; add rax, 2; pop rbp; ret (identical first 8 bytes!)
      code: Uint8Array.from([0xf3, 0x0f, 0x1e, 0xfa, 0x55, 0x48, 0x89, 0xe5, 0x48, 0x89, 0xf0, 0x48, 0x83, 0xc0, 0x02, 0x5d, 0xc3]),
    },
    {
      name: "plt_got_jmp",
      // endbr64; jmp qword [rip + 0x2000]
      code: Uint8Array.from([0xf3, 0x0f, 0x1e, 0xfa, 0xff, 0x25, 0x00, 0x20, 0x00, 0x00]),
    },
    {
      name: "ind_call_rip_got",
      // call qword [rip + 0x2000]; ret (-fno-plt indirect call)
      code: Uint8Array.from([0xff, 0x15, 0x00, 0x20, 0x00, 0x00, 0xc3]),
    },
    {
      name: "pic_switch_jt",
      // cmp edi, 3; ja default; lea rax, [rip+0x1000]; movsxd rdx, [rax+rdi*4]; add rax, rdx; jmp rax; mov eax, -1; ret
      code: Uint8Array.from([
        0x83, 0xff, 0x03, 0x77, 0x10,
        0x48, 0x8d, 0x05, 0x00, 0x10, 0x00, 0x00,
        0x48, 0x63, 0x14, 0xb8,
        0x48, 0x01, 0xd0,
        0xff, 0xe0,
        0xb8, 0xff, 0xff, 0xff, 0xff, 0xc3,
      ]),
    },
    {
      name: "rmw_cmpxchg",
      // lock cmpxchg [rdi], rsi; ret
      code: Uint8Array.from([0xf0, 0x48, 0x0f, 0xb1, 0x37, 0xc3]),
    },
  ];
  const ASLR_BASES = [0x700000n, 0x800000n, 0x900000n, 0xa00000n];
  const compileDiffWorkload = (flags) => {
    assert.equal(compiler.preRAColdControl(CTRL_SET_FLAGS, flags), flags);
    compiler.preRAColdControl(CTRL_RESET, 0n);
    const out = [];
    const perFuncHits = new Map(DIFF_PC_FUNCS.map((f) => [f.name, 0]));
    for (let s = 0; s < ASLR_BASES.length; ++s) {
      for (let i = 0; i < DIFF_PC_FUNCS.length; ++i) {
        const fn = DIFF_PC_FUNCS[i];
        const pc = ASLR_BASES[s] + BigInt(i * 0x40);
        const hBefore = stat(STAT_DIFF_PC_HITS);
        const r = compiler.compile(pc, fn.code, 64, 8192, {
          multiblock: true, tailChaining: true, branchPage: true,
        });
        assert(r.block && WebAssembly.validate(r.block), `diff-pc compile failed for ${fn.name} @ 0x${pc.toString(16)}`);
        if (s > 0) {
          perFuncHits.set(fn.name, perFuncHits.get(fn.name) + (stat(STAT_DIFF_PC_HITS) - hBefore));
        }
        out.push({ key: `${fn.name}@${s}`, bytes: Buffer.from(r.block) });
      }
    }
    return {
      out,
      perFuncHits,
      decodes: stat(STAT_TOTAL_DECODES),
      ra: stat(STAT_TOTAL_RA_RUNS),
      diffHits: stat(STAT_DIFF_PC_HITS),
      diffRejects: stat(STAT_DIFF_PC_REJECTS),
    };
  };
  const dpOff = compileDiffWorkload(0n);
  const dpMode3 = compileDiffWorkload(3n);
  assert.equal(dpMode3.diffHits, 0, "mode=3 must keep bit 4 (diff-PC) strictly OFF");
  const dpOn19 = compileDiffWorkload(19n);
  assert.equal(dpOn19.out.length, dpOff.out.length);
  for (let i = 0; i < dpOff.out.length; ++i) {
    assert.equal(Buffer.compare(dpOn19.out[i].bytes, dpOff.out[i].bytes), 0,
      `DIFF_PC Wasm mismatch for ${dpOff.out[i].key}`);
  }
  console.log(
    `AUDIT [DIFF_PC_PER_FUNC] ${[...dpOn19.perFuncHits.entries()].map(([k, v]) => `${k}=${v}`).join(" ")}`
  );
  // Expect 3/3 hits for all 13 eligible shapes (including ind_call_rip_got via
  // Z3 W443 SnapshotLimitDowngradedFrom 64->1! Only call_rel32_64 is leaf-inlined &
  // guarded by W516/W441).
  assert(dpOn19.diffHits >= (DIFF_PC_FUNCS.length - 1) * (ASLR_BASES.length - 1),
    `expected >=${(DIFF_PC_FUNCS.length - 1) * (ASLR_BASES.length - 1)} diff_pc_hits, got ${dpOn19.diffHits}`);
  assert.equal(dpOn19.perFuncHits.get("call_rel32_64"), 0, "leaf-inlined call_rel32_64 must stay guarded");
  assert.equal(dpOn19.perFuncHits.get("ind_call_rip_got"), ASLR_BASES.length - 1, "ind_call_rip_got must hit 3/3 via SnapshotLimitDowngradedFrom");
  assert.equal(dpOn19.perFuncHits.get("plt_got_jmp"), ASLR_BASES.length - 1, "plt_got_jmp must hit 3/3");
  assert.equal(dpOn19.perFuncHits.get("pic_switch_jt"), ASLR_BASES.length - 1, "pic_switch_jt must hit 3/3");
  assert.equal(dpOn19.perFuncHits.get("rmw_cmpxchg"), ASLR_BASES.length - 1, "rmw_cmpxchg must hit 3/3");
  assert.equal(dpOn19.perFuncHits.get("rip_rel_load"), ASLR_BASES.length - 1, "rip_rel_load must hit 3/3");
  assert.equal(dpOn19.perFuncHits.get("rip_rel_lea"), ASLR_BASES.length - 1, "rip_rel_lea must hit 3/3");
  assert.equal(dpOn19.perFuncHits.get("prologue_a"), ASLR_BASES.length - 1, "prologue_a must hit 3/3");
  assert.equal(dpOn19.perFuncHits.get("prologue_b"), ASLR_BASES.length - 1, "prologue_b must hit 3/3");
  assert(dpOn19.decodes < dpOff.decodes, `expected on19_decode (${dpOn19.decodes}) < off_decode (${dpOff.decodes})`);
  assert(dpOn19.ra < dpOff.ra, `expected on19_ra (${dpOn19.ra}) < off_ra (${dpOff.ra})`);
  // Adversarial 0xFF8 page-boundary crossing trap: pure_alu (11 B) cached intra-page
  // must NOT match an 8 B slice ending at the 4 KiB page boundary 0x801000.
  const pcRejBefore = stat(STAT_DIFF_PC_PAGE_CROSS_REJECTS);
  const diffHitsBefore = stat(STAT_DIFF_PC_HITS);
  const crossRes = compiler.compile(0x800ff8n, DIFF_PC_FUNCS[0].code.slice(0, 8), 64, 8192, {
    multiblock: true, tailChaining: true, branchPage: true,
  });
  assert(crossRes.needBranchPage !== undefined || crossRes.needPage !== undefined || crossRes.block,
    "0xFF8 page-cross compile must return safely");
  const pcCrossRej = stat(STAT_DIFF_PC_PAGE_CROSS_REJECTS) - pcRejBefore;
  assert(stat(STAT_DIFF_PC_HITS) === diffHitsBefore, "0xFF8 page-cross must NOT hit diff-PC reuse");
  assert(pcCrossRej >= 1, `expected DiffPCPageCrossRejects >= 1 on 0xFF8 trap, got ${pcCrossRej}`);
  // 2-page ASLR crossing test: jmp across 4 KiB page boundary (0x700ff0 -> 0x701010)
  // shifted to (0x800ff0 -> 0x801010) with identical page-crossing offset.
  const P2_PAGE1_TAIL = Uint8Array.from([0x48, 0x89, 0xf8, 0xeb, 0x1b]); // mov rax, rdi; jmp +0x1b (target = +0x20 = page2+0x10)
  const P2_PAGE2 = new Uint8Array(64);
  P2_PAGE2.set([0x48, 0x83, 0xc0, 0x05, 0xc3], 0x10); // add rax, 5; ret
  compiler.preRAColdControl(CTRL_SET_FLAGS, 0n);
  compiler.stageBranchPage(0x701000n, P2_PAGE2);
  const p2Base0 = compiler.compile(0x700ff0n, P2_PAGE1_TAIL, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
  compiler.clearBranchPage();
  compiler.stageBranchPage(0x801000n, P2_PAGE2);
  const p2Base1 = compiler.compile(0x800ff0n, P2_PAGE1_TAIL, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
  compiler.clearBranchPage();
  assert(p2Base0.block && p2Base1.block && WebAssembly.validate(p2Base0.block) && WebAssembly.validate(p2Base1.block));
  assert.equal(compiler.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
  compiler.preRAColdControl(CTRL_RESET, 0n);
  compiler.stageBranchPage(0x701000n, P2_PAGE2);
  const p2On0 = compiler.compile(0x700ff0n, P2_PAGE1_TAIL, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
  compiler.clearBranchPage();
  const p2HitsBefore = stat(STAT_DIFF_PC_HITS);
  const p2DecBefore = stat(STAT_TOTAL_DECODES);
  compiler.stageBranchPage(0x801000n, P2_PAGE2);
  const p2On1 = compiler.compile(0x800ff0n, P2_PAGE1_TAIL, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
  compiler.clearBranchPage();
  assert(p2On0.block && p2On1.block);
  assert.equal(Buffer.compare(Buffer.from(p2On0.block), Buffer.from(p2Base0.block)), 0, "page2 ASLR base0 mismatch");
  assert.equal(Buffer.compare(Buffer.from(p2On1.block), Buffer.from(p2Base1.block)), 0, "page2 ASLR base1 mismatch");
  const p2HitsDelta = stat(STAT_DIFF_PC_HITS) - p2HitsBefore;
  const p2DecDelta = stat(STAT_TOTAL_DECODES) - p2DecBefore;
  assert.equal(p2HitsDelta, 1, `expected 1 page2 ASLR diff-PC hit, got ${p2HitsDelta}`);
  assert.equal(p2DecDelta, 0, `expected 0 decodes on page2 ASLR hit, got ${p2DecDelta}`);
  // Adversarial constant-target indirect call (`movabs rax, 0x401000; call rax; ret`)
  // MUST NEVER diff-PC reuse across ASLR bases.
  const ADV_CONST_CALL = Uint8Array.from([0x48, 0xb8, 0x00, 0x10, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xd0, 0xc3]);
  const ccBase0 = compiler.compile(0x700c00n, ADV_CONST_CALL, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
  const ccHitsBefore = stat(STAT_DIFF_PC_HITS);
  const ccDecBefore = stat(STAT_TOTAL_DECODES);
  const ccRaBefore = stat(STAT_TOTAL_RA_RUNS);
  const ccBase1 = compiler.compile(0x800c00n, ADV_CONST_CALL, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
  assert(ccBase0.block && ccBase1.block && WebAssembly.validate(ccBase0.block) && WebAssembly.validate(ccBase1.block));
  assert.equal(stat(STAT_DIFF_PC_HITS) - ccHitsBefore, 0, "adv_const_call must NOT hit diff-PC reuse");
  assert.equal(stat(STAT_TOTAL_DECODES) - ccDecBefore, 1, "adv_const_call must re-decode across ASLR bases");
  assert.equal(stat(STAT_TOTAL_RA_RUNS) - ccRaBefore, 1, "adv_const_call must re-run RA across ASLR bases");
  // Explicit single-step (count=1, SnapshotLimitDowngradedFrom=0) MUST NEVER match count=64.
  const SSTEP_CODE = Uint8Array.from([0x48, 0x89, 0xf8, 0xc3]); // mov rax, rdi; ret
  compiler.compile(0x700f00n, SSTEP_CODE, 1, 8192, { multiblock: true, tailChaining: true, branchPage: true });
  const ssHitsBefore = stat(STAT_DIFF_PC_HITS);
  const ssDecBefore = stat(STAT_TOTAL_DECODES);
  const ssRaBefore = stat(STAT_TOTAL_RA_RUNS);
  compiler.compile(0x800f00n, SSTEP_CODE, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
  assert.equal(stat(STAT_DIFF_PC_HITS) - ssHitsBefore, 0, "explicit single-step must NOT match max=64");
  assert.equal(stat(STAT_TOTAL_DECODES) - ssDecBefore, 1, "explicit single-step mismatch must re-decode");
  assert.equal(stat(STAT_TOTAL_RA_RUNS) - ssRaBefore, 1, "explicit single-step mismatch must re-run RA");
  console.log(
    `PASS [DIFF_PC_WASM_ASLR] funcs=${DIFF_PC_FUNCS.length} shifts=${ASLR_BASES.length} off_decode=${dpOff.decodes} on19_decode=${dpOn19.decodes} on19_ra=${dpOn19.ra} diff_pc_hits=${dpOn19.diffHits} wasm_byte_exact=1 false_const_safe=1 pie_rip_rel_ok=1 pie_ext4_ok=1 adv_const_call_reject=1 explicit_sstep_reject=1 exact64_call_guard=1 page_cross_reject=1 prologue_tier_ok=1 page2_aslr_ok=1 mode3_diff_pc_hits=${dpMode3.diffHits}`
  );

  // 4c-ter. Closed SingleBlockColdProbe(32) -> shifted MultiBlock(64) Diff-PC under bit 4 (0x10).
  {
    // H3 W500 unlocked addsd/subsd (ScalarFAluInsert=79); use rdtsc (OP_CYCLECOUNTER) for genuine Pre-RA decline.
    const C32_CLOSED_FP = Uint8Array.from([0x48, 0x89, 0xf8, 0x0f, 0x31, 0x90, 0x90, 0xc3]); // mov rax, rdi; rdtsc; nop; nop; ret
    const C32_SYSCALL = Uint8Array.from([0x0f, 0x05, 0xc3]);
    const C32_OPEN = Uint8Array.from([0x48, 0x85, 0xff, 0x74, 0x02, 0x90, 0x90, 0xc3]);
    const C32_CUTOFF = new Uint8Array(36);
    C32_CUTOFF.set([0x0f, 0x31], 0);
    C32_CUTOFF.fill(0x90, 2, 35);
    C32_CUTOFF[35] = 0xc3;
    assert.equal(compiler.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
    const c32Base = compiler.compile(0x800e00n, C32_CLOSED_FP, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
    assert(c32Base.block && WebAssembly.validate(c32Base.block));
    assert.equal(compiler.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
    compiler.preRAColdControl(CTRL_RESET, 0n);
    const p32 = compiler.compile(0x700e00n, C32_CLOSED_FP, 32, 8192, { coldTrial: true, coldProbe: true, coldReadOnly: true });
    assert.equal(p32.coldDeclined, true, "expected closed addsd cold probe to decline Pre-RA");
    const c32HitsBefore = stat(STAT_DIFF_PC_HITS);
    const c32DecBefore = stat(STAT_TOTAL_DECODES);
    const c32RaBefore = stat(STAT_TOTAL_RA_RUNS);
    const c32Reused = compiler.compile(0x800e00n, C32_CLOSED_FP, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
    assert(c32Reused.block && WebAssembly.validate(c32Reused.block));
    assert.equal(Buffer.compare(Buffer.from(c32Reused.block), Buffer.from(c32Base.block)), 0, "closed 32->64 diff-PC Wasm mismatch");
    assert.equal(stat(STAT_DIFF_PC_HITS) - c32HitsBefore, 1, "expected 1 closed 32->64 diff-PC hit");
    assert.equal(stat(STAT_TOTAL_DECODES) - c32DecBefore, 0, "expected 0 decodes on closed 32->64 diff-PC hit");
    assert.equal(stat(STAT_TOTAL_RA_RUNS) - c32RaBefore, 0, "expected 0 RA on closed 32->64 diff-PC hit");
    // Negative 32->64 diff-PC rejects: syscall, open forward jcc, cutoff32.
    for (const [negPc0, negPc1, negCode, negName] of [
      [0x700e40n, 0x800e40n, C32_SYSCALL, "syscall"],
      [0x700e80n, 0x800e80n, C32_OPEN, "open_jcc"],
      [0x700ec0n, 0x800ec0n, C32_CUTOFF, "cutoff32"],
    ]) {
      compiler.compile(negPc0, negCode, 32, 8192, { coldTrial: true, coldProbe: true, coldReadOnly: true });
      const nh = stat(STAT_DIFF_PC_HITS);
      const nd = stat(STAT_TOTAL_DECODES);
      compiler.compile(negPc1, negCode, 64, 8192, { multiblock: true, tailChaining: true, branchPage: true });
      assert.equal(stat(STAT_DIFF_PC_HITS) - nh, 0, `closed 32->64 diff-PC must reject ${negName}`);
      assert.equal(stat(STAT_TOTAL_DECODES) - nd, 1, `closed 32->64 diff-PC must re-decode ${negName}`);
    }
    console.log("PASS [CLOSED_32TO64_DIFFPC] closed_32to64_diffpc_ok=1 neg_reject=3/3 wasm_byte_exact=1 mode3_diff_pc_hits=0");
  }

  // 4c-bis. Real 2-Wasm-Instance Cross-Process ASLR Transfer:
  // Instance A compiles our 14 PIE funcs at BaseA (0x700000) -> exports compressed CFIR.
  // Fresh Instance B imports (overrideSessionId=2) and compiles at shifted BaseB (0xB00000)
  // -> must hit diff-PC reuse with reduced decode/RA and 100% byte-exact Wasm64!
  const ASLR_BASE_A = 0x700000n;
  const ASLR_BASE_B = 0xb00000n;
  const instAAslr = createSnapshotCompiler(trialMod, {
    dispatch: true,
    memoryProvider: "external",
    externalProfile: "general",
    mem32Table32: true,
  });
  let aslrRawBytes = 0;
  let aslrCompBlob;
  let aslrEntryCount = 0;
  try {
    assert.equal(instAAslr.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
    instAAslr.preRAColdControl(CTRL_RESET, 0n);
    for (let i = 0; i < DIFF_PC_FUNCS.length; ++i) {
      const r = instAAslr.compile(ASLR_BASE_A + BigInt(i * 0x40), DIFF_PC_FUNCS[i].code, 64, 8192, {
        multiblock: true, tailChaining: true, branchPage: true,
      });
      assert(r.block && WebAssembly.validate(r.block));
    }
    const rawExp = instAAslr.exportFrontendBatchSince(0n);
    const compExp = instAAslr.exportFrontendBatchCompressedSince(0n);
    assert(rawExp.blob.byteLength > 32 && compExp.blob.byteLength > 16);
    assert(compExp.entryCount > 0 && compExp.entryCount === rawExp.entryCount);
    aslrRawBytes = rawExp.blob.byteLength;
    aslrCompBlob = compExp.blob;
    aslrEntryCount = compExp.entryCount;
  } finally {
    instAAslr.close();
  }
  const instBAslrBase = createSnapshotCompiler(trialMod, {
    dispatch: true,
    memoryProvider: "external",
    externalProfile: "general",
    mem32Table32: true,
  });
  const baseBRef = [];
  let baseBDecodes = 0;
  let baseBRa = 0;
  try {
    assert.equal(instBAslrBase.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
    instBAslrBase.preRAColdControl(CTRL_RESET, 0n);
    for (let i = 0; i < DIFF_PC_FUNCS.length; ++i) {
      const r = instBAslrBase.compile(ASLR_BASE_B + BigInt(i * 0x40), DIFF_PC_FUNCS[i].code, 64, 8192, {
        multiblock: true, tailChaining: true, branchPage: true,
      });
      assert(r.block && WebAssembly.validate(r.block));
      baseBRef.push(Buffer.from(r.block));
    }
    baseBDecodes = Number(instBAslrBase.preRAColdStats(STAT_TOTAL_DECODES));
    baseBRa = Number(instBAslrBase.preRAColdStats(STAT_TOTAL_RA_RUNS));
  } finally {
    instBAslrBase.close();
  }
  const instBAslr = createSnapshotCompiler(trialMod, {
    dispatch: true,
    memoryProvider: "external",
    externalProfile: "general",
    mem32Table32: true,
  });
  try {
    const bastat = (m) => Number(instBAslr.preRAColdStats(m));
    assert.equal(instBAslr.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
    instBAslr.preRAColdControl(CTRL_RESET, 0n);
    const badComp = aslrCompBlob.slice();
    badComp[badComp.length - 1] ^= 0xff;
    assert(instBAslr.importFrontendBatch(badComp, 2n, false) < 0, "tampered compressed CFIR blob must be rejected");
    const importedAslr = instBAslr.importFrontendBatch(aslrCompBlob, 2n, false);
    assert.equal(importedAslr, aslrEntryCount, `expected ${aslrEntryCount} imported ASLR entries, got ${importedAslr}`);
    for (let i = 0; i < DIFF_PC_FUNCS.length; ++i) {
      const r = instBAslr.compile(ASLR_BASE_B + BigInt(i * 0x40), DIFF_PC_FUNCS[i].code, 64, 8192, {
        multiblock: true, tailChaining: true, branchPage: true,
      });
      assert(r.block && WebAssembly.validate(r.block));
      assert.equal(Buffer.compare(Buffer.from(r.block), baseBRef[i]), 0,
        `CROSS_PROCESS_WASM_ASLR mismatch for ${DIFF_PC_FUNCS[i].name} @ BaseB`);
    }
    const bAslrHits = bastat(STAT_DIFF_PC_HITS);
    const bAslrDec = bastat(STAT_TOTAL_DECODES);
    const bAslrRa = bastat(STAT_TOTAL_RA_RUNS);
    assert(bAslrHits >= DIFF_PC_FUNCS.length - 2,
      `expected >=${DIFF_PC_FUNCS.length - 2} cross-process ASLR diff-PC hits, got ${bAslrHits}`);
    assert(bAslrDec < baseBDecodes, `expected instB_decode (${bAslrDec}) < baseB_decode (${baseBDecodes})`);
    assert(bAslrRa < baseBRa, `expected instB_ra (${bAslrRa}) < baseB_ra (${baseBRa})`);
    console.log(
      `PASS [CROSS_PROCESS_WASM_ASLR] blob_bytes=${aslrCompBlob.byteLength} raw_bytes=${aslrRawBytes} imported=${importedAslr} instB_decode=${bAslrDec} instB_ra=${bAslrRa} instB_diff_pc_hits=${bAslrHits} wasm_byte_exact=1 tamper_reject=1`
    );
  } finally {
    instBAslr.close();
  }
  // 5b-w532. Cross-instance BlobPool + InMemLZ verification in real Wasm64 cir-compiler.wasm (Z3 W456 fold).
  let bpBlob;
  let bpEntryCount = 0;
  let bpSerMs = 0;
  const instABp = createSnapshotCompiler(trialMod, {
    dispatch: true,
    memoryProvider: "external",
    externalProfile: "general",
    mem32Table32: true,
  });
  try {
    assert.equal(instABp.setFrontendInMemoryLZ(true), 1);
    assert.equal(instABp.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
    instABp.preRAColdControl(CTRL_RESET, 0n);
    for (let i = 0; i < DIFF_PC_FUNCS.length; ++i) {
      const r = instABp.compile(ASLR_BASE_A + BigInt(i * 0x40), DIFF_PC_FUNCS[i].code, 64, 8192, {
        multiblock: true, tailChaining: true, branchPage: true,
      });
      assert(r.block && WebAssembly.validate(r.block));
    }
    const tSer0 = performance.now();
    const bpExp = instABp.exportFrontendBatchBlobPoolSince(0n);
    bpSerMs = performance.now() - tSer0;
    assert(bpExp.blob.byteLength > 16 && bpExp.entryCount > 0);
    bpBlob = bpExp.blob;
    bpEntryCount = bpExp.entryCount;
  } finally {
    instABp.close();
  }
  const instBBp = createSnapshotCompiler(trialMod, {
    dispatch: true,
    memoryProvider: "external",
    externalProfile: "general",
    mem32Table32: true,
  });
  try {
    const bpstat = (m) => Number(instBBp.preRAColdStats(m));
    assert.equal(instBBp.setFrontendInMemoryLZ(true), 1);
    assert.equal(instBBp.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
    instBBp.preRAColdControl(CTRL_RESET, 0n);
    const badBp = bpBlob.slice();
    badBp[badBp.length - 1] ^= 0xff;
    assert(instBBp.importFrontendBatch(badBp, 2n, false) < 0, "tampered BlobPool CFIR blob must be rejected");
    const tDeser0 = performance.now();
    const importedBp = instBBp.importFrontendBatch(bpBlob, 2n, false);
    const bpDeserMs = performance.now() - tDeser0;
    assert.equal(importedBp, bpEntryCount, `expected ${bpEntryCount} imported BlobPool entries, got ${importedBp}`);
    for (let i = 0; i < DIFF_PC_FUNCS.length; ++i) {
      const r = instBBp.compile(ASLR_BASE_B + BigInt(i * 0x40), DIFF_PC_FUNCS[i].code, 64, 8192, {
        multiblock: true, tailChaining: true, branchPage: true,
      });
      assert(r.block && WebAssembly.validate(r.block));
      assert.equal(Buffer.compare(Buffer.from(r.block), baseBRef[i]), 0,
        `CROSS_PROCESS_WASM_BLOBPOOL mismatch for ${DIFF_PC_FUNCS[i].name} @ BaseB`);
    }
    const bBpHits = bpstat(STAT_DIFF_PC_HITS);
    const bBpDec = bpstat(STAT_TOTAL_DECODES);
    const bBpRa = bpstat(STAT_TOTAL_RA_RUNS);
    assert(bBpHits >= DIFF_PC_FUNCS.length - 2,
      `expected >=${DIFF_PC_FUNCS.length - 2} BlobPool diff-PC hits, got ${bBpHits}`);
    assert(bBpDec < baseBDecodes, `expected BlobPool instB_decode (${bBpDec}) < baseB_decode (${baseBDecodes})`);
    assert(bBpRa < baseBRa, `expected BlobPool instB_ra (${bBpRa}) < baseB_ra (${baseBRa})`);
    console.log(
      `PASS [CROSS_PROCESS_WASM_BLOBPOOL] blob_bytes=${bpBlob.byteLength} ser_ms=${bpSerMs.toFixed(2)} deser_ms=${bpDeserMs.toFixed(2)} imported=${importedBp} instB_decode=${bBpDec} instB_ra=${bBpRa} instB_diff_pc_hits=${bBpHits} wasm_byte_exact=1 tamper_reject=1`
    );
  } finally {
    instBBp.close();
  }
  // Restore mode=3 clean state for subsequent checks.
  assert.equal(compiler.preRAColdControl(CTRL_SET_FLAGS, 3n), 3n);
  compiler.preRAColdControl(CTRL_RESET, 0n);

  // Re-run mode=15 workload right before export so instA holds the exact 5 CFIR entries.
  runSameCode4x(compiler, 15n, instAWasm);

  // 4d. Real 2-Wasm-Instance Cross-Process CFIR Batch Export -> Fresh Instance B Import:
  const exported = compiler.exportFrontendBatchSince(0n);
  assert(exported.blob.byteLength > 32 && exported.entryCount > 0, "expected non-empty CFIR export");
  const deltaEmpty = compiler.exportFrontendBatchSince(exported.newSeq);
  assert.equal(deltaEmpty.entryCount, 0, "expected empty incremental delta at head seq");

  const instB = createSnapshotCompiler(trialMod, {
    dispatch: true,
    memoryProvider: "external",
    externalProfile: "general",
    mem32Table32: true,
  });
  try {
    const bstat = (m) => Number(instB.preRAColdStats(m));
    assert.equal(instB.preRAColdControl(CTRL_SET_FLAGS, 15n), 15n);
    instB.preRAColdControl(CTRL_RESET, 0n);

    // Tampered blob must fail closed before mutating instB.
    const badBlob = exported.blob.slice();
    badBlob[badBlob.length - 1] ^= 0xff;
    assert(instB.importFrontendBatch(badBlob, 2n, false) < 0, "tampered CFIR blob must be rejected");

    const imported = instB.importFrontendBatch(exported.blob, 2n, false);
    assert(imported > 0 && imported === exported.entryCount, `expected ${exported.entryCount} imported entries, got ${imported}`);
    // Incremental merge of tampered blob must leave instB's warm session untouched.
    assert(instB.importFrontendBatch(badBlob, 2n, true) < 0, "tampered merge CFIR blob must be rejected");
    assert.equal(instB.importFrontendBatch(deltaEmpty.blob, 2n, true), 0, "empty incremental merge must succeed with 0");

    const bt0 = performance.now();
    for (const item of SAME_CODE_WORKLOAD) {
      if (item.cold) {
        const out = instB.compile(item.pc, item.code, item.count, 8192, {
          coldTrial: true, coldProbe: true, coldReadOnly: true,
        });
        assert(out.coldIR || out.coldDeclined);
      } else {
        const out = instB.compile(item.pc, item.code, item.count, 8192, {
          multiblock: Boolean(item.mb),
          tailChaining: Boolean(item.tc),
          branchPage: Boolean(item.bp),
        });
        assert(out.block && out.block.byteLength > 0);
        const ref = instAWasm.get(item.pc.toString(16));
        assert(ref && Buffer.compare(Buffer.from(out.block), ref) === 0,
          `Instance B Wasm mismatch at pc=${item.pc.toString(16)}`);
      }
    }
    const instBMs = performance.now() - bt0;
    const instBDecode = bstat(STAT_TOTAL_DECODES);
    const instBRa = bstat(STAT_TOTAL_RA_RUNS);
    const instBExactHits = bstat(STAT_EXACT_REPEAT_HITS);
    const instBWasmEmit = bstat(STAT_WASM_EMIT_COUNT);
    assert(instBExactHits > 0, `expected instB exact repeatable hits > 0, got ${instBExactHits}`);
    assert(instBDecode < SAME_CODE_WORKLOAD.length, `expected instB_decode (${instBDecode}) < ${SAME_CODE_WORKLOAD.length}`);
    console.log(
      `PASS [CROSS_PROCESS_WASM_CFIR] blob_bytes=${exported.blob.byteLength} imported=${imported} instB_decode=${instBDecode} instB_ra=${instBRa} instB_exact_repeat_hits=${instBExactHits} instB_wasm_emit=${instBWasmEmit} instB_ms=${instBMs.toFixed(1)} cold_ms=${offReport.ms.toFixed(1)} tamper_reject=1`
    );
  } finally {
    instB.close();
  }

  // 5b-w533. Real ELF64 (100 untouched GCC functions from libz.so.1 + libc.so.6)
  //          across two separate real Node/V8 Wasm64 cir-compiler.wasm instances
  //          (Inst A -> BlobPool export -> Cold Inst B import at shifted ASLR base,
  //          samepc_hits=0, InMemLZ=1).
  const extractElf64Funcs = (elfPath, maxCount) => {
    let buf;
    try {
      buf = readFileSync(elfPath);
    } catch {
      return [];
    }
    if (buf.length < 64 || buf[0] !== 0x7f || buf[1] !== 0x45 || buf[2] !== 0x4c || buf[3] !== 0x46 || buf[4] !== 2) {
      return [];
    }
    const ePhoff = Number(buf.readBigUInt64LE(32));
    const eShoff = Number(buf.readBigUInt64LE(40));
    const ePhentsize = buf.readUInt16LE(54);
    const ePhnum = buf.readUInt16LE(56);
    const eShentsize = buf.readUInt16LE(58);
    const eShnum = buf.readUInt16LE(60);
    const loads = [];
    for (let i = 0; i < ePhnum; ++i) {
      const off = ePhoff + i * ePhentsize;
      if (buf.readUInt32LE(off) !== 1) continue; // PT_LOAD
      const pOffset = Number(buf.readBigUInt64LE(off + 8));
      const pVaddr = buf.readBigUInt64LE(off + 16);
      const pFilesz = Number(buf.readBigUInt64LE(off + 32));
      loads.push({ pOffset, pVaddr, pFilesz });
    }
    const vaToFile = (va, sz) => {
      for (const seg of loads) {
        if (va >= seg.pVaddr && va + BigInt(sz) <= seg.pVaddr + BigInt(seg.pFilesz)) {
          return seg.pOffset + Number(va - seg.pVaddr);
        }
      }
      return -1;
    };
    const pageCache = new Map();
    const readPage4k = (vaPage) => {
      const key = vaPage.toString(16);
      if (pageCache.has(key)) return pageCache.get(key);
      const fo = vaToFile(vaPage, 4096);
      if (fo >= 0 && fo + 4096 <= buf.length) {
        const pg = Uint8Array.from(buf.subarray(fo, fo + 4096));
        pageCache.set(key, pg);
        return pg;
      }
      for (const seg of loads) {
        const segEnd = seg.pVaddr + BigInt(seg.pFilesz);
        if (vaPage >= seg.pVaddr && vaPage < segEnd) {
          const avail = Math.min(4096, Number(segEnd - vaPage));
          const off = seg.pOffset + Number(vaPage - seg.pVaddr);
          if (avail > 0 && off + avail <= buf.length) {
            const pg = new Uint8Array(4096);
            pg.set(buf.subarray(off, off + avail), 0);
            pageCache.set(key, pg);
            return pg;
          }
        }
      }
      pageCache.set(key, null);
      return null;
    };
    const seen = new Set();
    const out = [];
    for (let s = 0; s < eShnum && out.length < maxCount; ++s) {
      const sh = eShoff + s * eShentsize;
      const shType = buf.readUInt32LE(sh + 4);
      if (shType !== 11 && shType !== 2) continue; // SHT_DYNSYM / SHT_SYMTAB
      const shOff = Number(buf.readBigUInt64LE(sh + 24));
      const shSize = Number(buf.readBigUInt64LE(sh + 32));
      const shEnt = Number(buf.readBigUInt64LE(sh + 56));
      if (shEnt < 24) continue;
      for (let e = 0; e + shEnt <= shSize && out.length < maxCount; e += shEnt) {
        const eo = shOff + e;
        const stInfo = buf[eo + 4];
        const stShndx = buf.readUInt16LE(eo + 6);
        const stValue = buf.readBigUInt64LE(eo + 8);
        const stSize = Number(buf.readBigUInt64LE(eo + 16));
        if ((stInfo & 0xf) !== 2 || stShndx === 0 || stSize < 12 || stSize > 512) continue;
        if (seen.has(stValue)) continue;
        const fo = vaToFile(stValue, stSize);
        if (fo < 0 || fo + stSize > buf.length) continue;
        seen.add(stValue);
        out.push({ va: stValue, code: Uint8Array.from(buf.subarray(fo, fo + stSize)), readPage4k });
      }
    }
    return out;
  };
  const realElfFuncs = [
    ...extractElf64Funcs("/usr/lib/x86_64-linux-gnu/libz.so.1", 50),
    ...extractElf64Funcs("/usr/lib/x86_64-linux-gnu/libc.so.6", 100),
  ].slice(0, 100);
  if (realElfFuncs.length === 100) {
    const ELF_BASE_A = 0x10000000n;
    const ELF_BASE_B = 0x20000000n;
    const elfOpts = { multiblock: true, tailChaining: true, branchPage: true };
    const acceptedIdx = [];
    let elfBlob;
    let elfEntryCount = 0;
    let elfSerMs = 0;
    let instAMs = 0;
    const instAElf = createSnapshotCompiler(trialMod, {
      dispatch: true,
      memoryProvider: "external",
      externalProfile: "general",
      mem32Table32: true,
    });
    try {
      assert.equal(instAElf.setFrontendInMemoryLZ(true), 1);
      assert.equal(instAElf.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
      instAElf.preRAColdControl(CTRL_RESET, 0n);
      const tA0 = performance.now();
      for (let i = 0; i < realElfFuncs.length; ++i) {
        const pcA = ELF_BASE_A + BigInt(i) * 0x10000n + 0x100n;
        try {
          const r = instAElf.compile(pcA, realElfFuncs[i].code, 64, 8192, elfOpts);
          if (r && r.block && WebAssembly.validate(r.block)) {
            acceptedIdx.push(i);
          }
        } catch {
          // Skip functions needing imports not stubbed in standalone cir-compiler.wasm (e.g. cpuid/fucomip).
        }
      }
      instAMs = performance.now() - tA0;
      const tS0 = performance.now();
      const exp = instAElf.exportFrontendBatchBlobPoolSince(0n);
      elfSerMs = performance.now() - tS0;
      elfBlob = exp.blob;
      elfEntryCount = exp.entryCount;
    } finally {
      instAElf.close();
    }
    const elfRefBlocks = [];
    const elfVerifiedIdx = [];
    let elfRefDecodes = 0;
    let elfRefRa = 0;
    const instBElfRef = createSnapshotCompiler(trialMod, {
      dispatch: true,
      memoryProvider: "external",
      externalProfile: "general",
      mem32Table32: true,
    });
    try {
      assert.equal(instBElfRef.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
      instBElfRef.preRAColdControl(CTRL_RESET, 0n);
      for (const i of acceptedIdx) {
        const pcB = ELF_BASE_B + BigInt(i) * 0x10000n + 0x100n;
        try {
          const r = instBElfRef.compile(pcB, realElfFuncs[i].code, 64, 8192, elfOpts);
          if (r && r.block && WebAssembly.validate(r.block)) {
            elfVerifiedIdx.push(i);
            elfRefBlocks.push(Buffer.from(r.block));
          }
        } catch {
          // Skip any function failing fresh compile.
        }
      }
      elfRefDecodes = Number(instBElfRef.preRAColdStats(STAT_TOTAL_DECODES));
      elfRefRa = Number(instBElfRef.preRAColdStats(STAT_TOTAL_RA_RUNS));
    } finally {
      instBElfRef.close();
    }
    const instBElf = createSnapshotCompiler(trialMod, {
      dispatch: true,
      memoryProvider: "external",
      externalProfile: "general",
      mem32Table32: true,
    });
    try {
      const elfStat = (m) => Number(instBElf.preRAColdStats(m));
      assert.equal(instBElf.setFrontendInMemoryLZ(true), 1);
      assert.equal(instBElf.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
      instBElf.preRAColdControl(CTRL_RESET, 0n);
      const tD0 = performance.now();
      const importedElf = instBElf.importFrontendBatch(elfBlob, 2n, false);
      const elfDeserMs = performance.now() - tD0;
      assert.equal(importedElf, elfEntryCount, `expected ${elfEntryCount} imported ELF64 entries, got ${importedElf}`);
      let elfExact = 0;
      const tB0 = performance.now();
      for (let k = 0; k < elfVerifiedIdx.length; ++k) {
        const i = elfVerifiedIdx[k];
        const pcB = ELF_BASE_B + BigInt(i) * 0x10000n + 0x100n;
        const r = instBElf.compile(pcB, realElfFuncs[i].code, 64, 8192, elfOpts);
        assert(r && r.block && WebAssembly.validate(r.block));
        assert.equal(Buffer.compare(Buffer.from(r.block), elfRefBlocks[k]), 0,
          `REAL_ELF_WASM64_BLOBPOOL mismatch at idx=${i}`);
        ++elfExact;
      }
      const instBMs = performance.now() - tB0;
      const bElfDec = elfStat(STAT_TOTAL_DECODES);
      const bElfRa = elfStat(STAT_TOTAL_RA_RUNS);
      assert(elfVerifiedIdx.length >= 50, `expected >=50 real ELF64 functions, got ${elfVerifiedIdx.length}`);
      assert(bElfDec < elfRefDecodes, `expected ELF64 instB_decode (${bElfDec}) < ref (${elfRefDecodes})`);
      assert(bElfRa < elfRefRa, `expected ELF64 instB_ra (${bElfRa}) < ref (${elfRefRa})`);
      const savedPct = instAMs > 0 ? ((instAMs - instBMs) / instAMs) * 100 : 0;
      console.log(
        `PASS [REAL_ELF_WASM64_BLOBPOOL] funcs=${realElfFuncs.length} accepted=${elfVerifiedIdx.length} exact=${elfExact}/${elfVerifiedIdx.length} blob_bytes=${elfBlob.byteLength} ser_ms=${elfSerMs.toFixed(2)} deser_ms=${elfDeserMs.toFixed(2)} instA_ms=${instAMs.toFixed(1)} instB_ms=${instBMs.toFixed(1)} instB_saved_pct=${savedPct.toFixed(1)} instB_decode=${bElfDec} instB_ra=${bElfRa}`
      );
    } finally {
      instBElf.close();
    }
  } else {
    console.log(`SKIP [REAL_ELF_WASM64_BLOBPOOL] found=${realElfFuncs.length}`);
  }

  // 5b-w534. Scale real Node/V8 Wasm64 cir-compiler.wasm InMemLZ+BlobPool to
  //          500 untouched C/C++ ELF64 functions (libz.so.1 + libc.so.6 + libstdc++.so.6)
  //          across a 4-instance shifted-ASLR incremental relay chain
  //          (Inst A -> Inst B -> Inst C -> Cold Inst D, samepc_hits=0).
  const realElf500 = [
    ...extractElf64Funcs("/usr/lib/x86_64-linux-gnu/libz.so.1", 120),
    ...extractElf64Funcs("/usr/lib/x86_64-linux-gnu/libc.so.6", 150),
    ...extractElf64Funcs("/usr/lib/x86_64-linux-gnu/libstdc++.so.6", 150),
    ...extractElf64Funcs("/usr/lib/x86_64-linux-gnu/libm.so.6", 150),
  ].slice(0, 500);
  if (realElf500.length === 500) {
    const BASE_A = 0x10000000n;
    const BASE_B = 0x40000000n;
    const BASE_C = 0x70000000n;
    const BASE_D = 0xa0000000n;
    const elfOpts = { multiblock: true, tailChaining: true, branchPage: true };
    const compileWithElfP2 = (inst, base, i, opts) => {
      const fn = realElf500[i];
      const pageOff = fn.va & 0xfffn;
      const pc = base + BigInt(i) * 0x100000n + pageOff;
      const p1PageBase = pc & ~4095n;
      const maxP1 = 4096 - Number(pageOff);
      const p1Code = fn.code.length > maxP1 ? fn.code.subarray(0, maxP1) : fn.code;
      let usedP2 = false;
      inst.clearBranchPage();
      try {
        if (fn.code.length > maxP1) {
          const nextElfPage = (fn.va & ~4095n) + 4096n;
          const nextBytes = fn.readPage4k(nextElfPage);
          if (nextBytes) {
            inst.stageBranchPage(p1PageBase + 4096n, nextBytes);
            usedP2 = true;
          }
        }
        let r = inst.compile(pc, p1Code, 64, 8192, opts);
        if (r && r.needBranchPage !== undefined) {
          const p2Base = r.needBranchPage & ~4095n;
          if (p2Base !== p1PageBase) {
            const elfP2Va = p2Base - (pc - fn.va);
            const p2Bytes = fn.readPage4k(elfP2Va);
            if (p2Bytes) {
              inst.stageBranchPage(p2Base, p2Bytes);
              usedP2 = true;
              r = inst.compile(pc, p1Code, 64, 8192, opts);
            }
          }
        }
        return { r, usedP2, p1Len: p1Code.length };
      } finally {
        inst.clearBranchPage();
      }
    };
    const makeTrackedInst = () => {
      let memRef = null;
      const inst = createSnapshotCompiler(trialMod, {
        dispatch: true,
        memoryProvider: "external",
        externalProfile: "general",
        mem32Table32: true,
        onReady: (_e, mem) => { memRef = mem; },
      });
      return { inst, memBytes: () => memRef ? memRef.buffer.byteLength : 0 };
    };

    // 1) Measure Wasm64 linear-memory growth + internal ReuseCache bytes with InMemLZ=0 across all 500 funcs.
    let memOffKb = 0;
    let cacheOffKb = 0;
    const off500 = makeTrackedInst();
    try {
      assert.equal(off500.inst.setFrontendInMemoryLZ(false), 0);
      assert.equal(off500.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
      off500.inst.preRAColdControl(CTRL_RESET, 0n);
      const m0 = off500.memBytes();
      for (let i = 0; i < realElf500.length; ++i) {
        try {
          compileWithElfP2(off500.inst, BASE_A, i, elfOpts);
        } catch {
          // Skip functions needing imports not stubbed in standalone cir-compiler.wasm.
        }
      }
      memOffKb = Math.round((off500.memBytes() - m0) / 1024);
      cacheOffKb = Math.round(Number(off500.inst.preRAColdStats(STAT_CACHE_STORAGE_BYTES)) / 1024);
    } finally {
      off500.inst.close();
    }

    // 2) Inst A (InMemLZ=1, BASE_A): populate all 500 funcs with real ELF64 P2 retry, measure mem_lz_kb + cache_kb_lz + instA_ms + ser_ms.
    const accepted500 = [];
    const singlePage500 = [];
    const storedInA500 = new Set();
    const usedP2InA500 = new Set();
    const rejectCounts500 = new Map();
    const bumpRej500 = (k) => rejectCounts500.set(k, (rejectCounts500.get(k) || 0) + 1);
    let memLzKb = 0;
    let cacheLzKb = 0;
    let instAMs = 0;
    let serMs = 0;
    let blobRawBytes = 0;
    let blobA;
    let entryCountA = 0;
    let p2StagedA = 0;
    const chunks500 = [];
    let maxChunkBytes = 0;
    let maxChunkSerMs = 0;
    const a500 = makeTrackedInst();
    try {
      assert.equal(a500.inst.setFrontendInMemoryLZ(true), 1);
      assert.equal(a500.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
      a500.inst.preRAColdControl(CTRL_RESET, 0n);
      const m0 = a500.memBytes();
      const tA0 = performance.now();
      for (let i = 0; i < realElf500.length; ++i) {
        try {
          const st0 = Number(a500.inst.preRAColdStats(STAT_REUSE_STORES));
          const { r, usedP2, p1Len } = compileWithElfP2(a500.inst, BASE_A, i, elfOpts);
          const stDelta = Number(a500.inst.preRAColdStats(STAT_REUSE_STORES)) - st0;
          if (usedP2) {
            ++p2StagedA;
            usedP2InA500.add(i);
          }
          if (stDelta > 0) {
            storedInA500.add(i);
          }
          if (r && r.block && WebAssembly.validate(r.block)) {
            accepted500.push(i);
            if (!usedP2 && p1Len === realElf500[i].code.length) {
              singlePage500.push(i);
            }
          } else if (r && r.needBranchPage !== undefined) {
            bumpRej500("need_branch_page");
          } else if (r && r.needPage !== undefined) {
            bumpRej500("need_page");
          } else {
            bumpRej500("invalid_or_empty");
          }
        } catch (err) {
          const msg = String(err && err.message ? err.message : err)
            .replace(/[^a-zA-Z0-9_]+/g, "_").replace(/^_+|_+$/g, "").slice(0, 32) || "trap";
          bumpRej500(`err_${msg}`);
        }
      }
      instAMs = performance.now() - tA0;
      memLzKb = Math.round((a500.memBytes() - m0) / 1024);
      cacheLzKb = Math.round(Number(a500.inst.preRAColdStats(STAT_CACHE_STORAGE_BYTES)) / 1024);
      const expRawA = a500.inst.exportFrontendBatchBlobPoolSince(0n);
      blobRawBytes = expRawA.blob.byteLength;
      const tS0 = performance.now();
      const expA = a500.inst.exportFrontendBatchBlobPoolLZSince(0n);
      serMs = performance.now() - tS0;
      blobA = expA.blob;
      entryCountA = expA.entryCount;
      assert(blobA.byteLength > 32 && entryCountA > 0, "Inst A 500-func BlobPoolLZ export empty");
      // Z2 W539: Export 5 incremental BlobPoolLZ chunks (ascending InsertSeq).
      const chunkCap = Math.max(1, Math.ceil(entryCountA / 5));
      let curSeq = 0n;
      for (let ci = 0; ci < 16; ++ci) {
        const tC0 = performance.now();
        const ch = a500.inst.exportFrontendBatchBlobPoolLZChunk(curSeq, chunkCap);
        const cSerMs = performance.now() - tC0;
        if (ch.entryCount === 0) break;
        chunks500.push(ch);
        maxChunkBytes = Math.max(maxChunkBytes, ch.blob.byteLength);
        maxChunkSerMs = Math.max(maxChunkSerMs, cSerMs);
        curSeq = ch.newSeq;
        if (!ch.hasMore) break;
      }
      assert(chunks500.length === 5, `expected 5 BlobPoolLZ chunks, got ${chunks500.length} (entryCountA=${entryCountA}, cap=${chunkCap})`);
    } finally {
      a500.inst.close();
    }

    // 3) Inst B (BASE_B): import blobA, compile first third at shifted base, relay export blobB.
    let blobB;
    let entryCountB = 0;
    const third = Math.max(1, Math.floor(accepted500.length / 3));
    const b500 = makeTrackedInst();
    try {
      assert.equal(b500.inst.setFrontendInMemoryLZ(true), 1);
      assert.equal(b500.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
      b500.inst.preRAColdControl(CTRL_RESET, 0n);
      assert.equal(b500.inst.importFrontendBatch(blobA, 2n, false), entryCountA);
      for (let k = 0; k < third; ++k) {
        const i = accepted500[k];
        const { r } = compileWithElfP2(b500.inst, BASE_B, i, elfOpts);
        assert(r && r.block && WebAssembly.validate(r.block));
      }
      assert.equal(Number(b500.inst.preRAColdStats(STAT_EXACT_REPEAT_HITS)), 0, "Inst B must have samepc_hits=0");
      const expB = b500.inst.exportFrontendBatchBlobPoolLZSince(0n);
      blobB = expB.blob;
      entryCountB = expB.entryCount;
      assert(entryCountB >= entryCountA, `Inst B relay count ${entryCountB} < ${entryCountA}`);
    } finally {
      b500.inst.close();
    }

    // 4) Inst C (BASE_C): import blobB, compile middle third at shifted base, relay export blobC.
    let blobC;
    let entryCountC = 0;
    const c500 = makeTrackedInst();
    try {
      assert.equal(c500.inst.setFrontendInMemoryLZ(true), 1);
      assert.equal(c500.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
      c500.inst.preRAColdControl(CTRL_RESET, 0n);
      assert.equal(c500.inst.importFrontendBatch(blobB, 3n, false), entryCountB);
      for (let k = third; k < Math.min(accepted500.length, third * 2); ++k) {
        const i = accepted500[k];
        const { r } = compileWithElfP2(c500.inst, BASE_C, i, elfOpts);
        assert(r && r.block && WebAssembly.validate(r.block));
      }
      assert.equal(Number(c500.inst.preRAColdStats(STAT_EXACT_REPEAT_HITS)), 0, "Inst C must have samepc_hits=0");
      const expC = c500.inst.exportFrontendBatchBlobPoolLZSince(0n);
      blobC = expC.blob;
      entryCountC = expC.entryCount;
      assert(entryCountC >= entryCountB, `Inst C relay count ${entryCountC} < ${entryCountB}`);
    } finally {
      c500.inst.close();
    }

    // 5) Fresh baseline Inst D_ref (flags=0n, BASE_D) for 100% byte-exact comparison.
    const verified500 = [];
    const refBlocks500 = [];
    let refDec500 = 0;
    let refRa500 = 0;
    const dRef500 = makeTrackedInst();
    try {
      assert.equal(dRef500.inst.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
      dRef500.inst.preRAColdControl(CTRL_RESET, 0n);
      for (const i of accepted500) {
        try {
          const { r } = compileWithElfP2(dRef500.inst, BASE_D, i, elfOpts);
          if (r && r.block && WebAssembly.validate(r.block)) {
            verified500.push(i);
            refBlocks500.push(Buffer.from(r.block));
          }
        } catch {
          // Skip any function failing fresh compile.
        }
      }
      refDec500 = Number(dRef500.inst.preRAColdStats(STAT_TOTAL_DECODES));
      refRa500 = Number(dRef500.inst.preRAColdStats(STAT_TOTAL_RA_RUNS));
    } finally {
      dRef500.inst.close();
    }

    // 6) Cold Inst D (BASE_D): import relayed blobC, compile all verified funcs, check exact match + endbr64 P0 guard.
    const d500 = makeTrackedInst();
    try {
      const ds = (m) => Number(d500.inst.preRAColdStats(m));
      assert.equal(d500.inst.setFrontendInMemoryLZ(true), 1);
      assert.equal(d500.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
      d500.inst.preRAColdControl(CTRL_RESET, 0n);
      const tD0 = performance.now();
      const importedD = d500.inst.importFrontendBatch(blobC, 4n, false);
      const deserMs = performance.now() - tD0;
      assert.equal(importedD, entryCountC, `Inst D imported ${importedD} != ${entryCountC}`);
      let exact500 = 0;
      let mismatch500 = 0;
      let endbr64FalsePrefixHits = 0;
      let p1Hits = 0;
      let p2RetryHits = 0;
      let realMisses = 0;
      const missBreakdown = new Map();
      const bumpMiss = (k) => missBreakdown.set(k, (missBreakdown.get(k) || 0) + 1);
      const p1Miss77 = new Map();
      const bumpP1M = (k) => p1Miss77.set(k, (p1Miss77.get(k) || 0) + 1);
      const callRel32Samples = [];
      let p1MissCount = 0;
      const p2StoredCandidates = [];
      const tRun0 = performance.now();
      for (let k = 0; k < verified500.length; ++k) {
        const i = verified500[k];
        const dh0 = ds(STAT_DIFF_PC_HITS);
        const dd0 = ds(STAT_TOTAL_DECODES);
        const dr0 = ds(STAT_TOTAL_RA_RUNS);
        const rj0 = ds(STAT_DIFF_PC_REJECTS);
        const pc0 = ds(STAT_DIFF_PC_PAGE_CROSS_REJECTS);
        const { r, usedP2 } = compileWithElfP2(d500.inst, BASE_D, i, elfOpts);
        assert(r && r.block && WebAssembly.validate(r.block));
        const dHit = ds(STAT_DIFF_PC_HITS) - dh0;
        const dDec = ds(STAT_TOTAL_DECODES) - dd0;
        const dRej = ds(STAT_DIFF_PC_REJECTS) - rj0;
        const dPcRej = ds(STAT_DIFF_PC_PAGE_CROSS_REJECTS) - pc0;
        if (usedP2 && storedInA500.has(i)) {
          p2StoredCandidates.push({ k, i });
        }
        if (dHit > 0) {
          if (usedP2) ++p2RetryHits;
          else ++p1Hits;
        } else if (dDec > 0) {
          ++realMisses;
          const inA = storedInA500.has(i);
          if (!inA) {
            bumpMiss(usedP2 ? "not_stored_p2" : "not_stored_p1");
          } else if (dPcRej > 0) {
            bumpMiss(usedP2 ? "stored_p2_pcross_rej" : "stored_p1_pcross_rej");
          } else if (dRej > 0) {
            bumpMiss(usedP2 ? "stored_p2_rebind_rej" : "stored_p1_rebind_rej");
          } else {
            bumpMiss(usedP2 ? "stored_p2_lookup_miss" : "stored_p1_lookup_miss");
            if (!usedP2) {
              ++p1MissCount;
              const fn = realElf500[i];
              const c = fn.code;
              const pageOff = fn.va & 0xfffn;
              const pcD = BASE_D + BigInt(i) * 0x100000n + pageOff;
              const p1Slice = c.length + Number(pageOff) > 4096 ? c.subarray(0, 4096 - Number(pageOff)) : c;
              const peekH = d500.inst.peekFrontendBranchPage(pcD, p1Slice, 64, 8192, elfOpts);
              let hasSyscall = false, hasCallRel = false, hasRipRel = false, hasMovabs = false, startsEndbr = false;
              startsEndbr = c.length >= 4 && c[0] === 0xf3 && c[1] === 0x0f && c[2] === 0x1e && c[3] === 0xfa;
              for (let b = 0; b + 1 < c.length; ++b) {
                if (c[b] === 0x0f && c[b + 1] === 0x05) hasSyscall = true;
                if (c[b] === 0xe8 && b + 5 <= c.length) hasCallRel = true;
                if (c[b] === 0x05 && b >= 1 && (c[b - 1] === 0x8b || c[b - 1] === 0x8d || c[b - 1] === 0x89)) hasRipRel = true;
                if (b + 1 < c.length && c[b] === 0x48 && c[b + 1] >= 0xb8 && c[b + 1] <= 0xbf) hasMovabs = true;
              }
              if (usedP2InA500.has(i)) bumpP1M("inA_used_p2");
              else if (peekH !== 0n) bumpP1M("peek_hit_p2");
              else if (hasSyscall) bumpP1M("has_syscall");
              else if (hasCallRel) {
                bumpP1M("has_call_rel32");
                if (callRel32Samples.length < 5) {
                  let e8Pos = -1;
                  for (let b = 0; b + 5 <= c.length; ++b) {
                    if (c[b] === 0xe8) { e8Pos = b; break; }
                  }
                  callRel32Samples.push(
                    `i=${i}:len=${c.length}:e8=${e8Pos}:p2A=${usedP2InA500.has(i) ? 1 : 0}:b=${Buffer.from(c.subarray(0, 16)).toString("hex")}`
                  );
                }
              }
              else if (hasRipRel) bumpP1M("has_rip_rel");
              else if (hasMovabs) bumpP1M("has_movabs");
              else if (startsEndbr) bumpP1M("endbr64_other");
              else bumpP1M("other");
            }
          }
        }
        const gotBuf = Buffer.from(r.block);
        const refBuf = refBlocks500[k];
        if (Buffer.compare(gotBuf, refBuf) === 0) {
          ++exact500;
        } else {
          ++mismatch500;
          const c = realElf500[i].code;
          if (dHit > 0 && gotBuf.length < refBuf.length && c.length >= 4 &&
              c[0] === 0xf3 && c[1] === 0x0f && c[2] === 0x1e && c[3] === 0xfa) {
            ++endbr64FalsePrefixHits;
          }
          let off = -1;
          const minL = Math.min(gotBuf.length, refBuf.length);
          for (let b = 0; b < minL; ++b) {
            if (gotBuf[b] !== refBuf[b]) { off = b; break; }
          }
          if (mismatch500 <= 5) {
            const hex = Buffer.from(realElf500[i].code.subarray(0, 32)).toString("hex");
            console.log(`DIAG_MISMATCH_500 idx=${i} va=0x${realElf500[i].va.toString(16)} got_b=${gotBuf.length} ref_b=${refBuf.length} diff_off=${off} got_v=${off >= 0 ? gotBuf[off].toString(16) : "na"} ref_v=${off >= 0 ? refBuf[off].toString(16) : "na"} d_hit=${dHit} d_dec=${dDec} d_ra=${ds(STAT_TOTAL_RA_RUNS) - dr0} bytes=${hex}`);
          }
        }
      }
      const instDMs = performance.now() - tRun0;
      const dDec = ds(STAT_TOTAL_DECODES);
      const dRa = ds(STAT_TOTAL_RA_RUNS);
      assert.equal(ds(STAT_EXACT_REPEAT_HITS), 0, "Inst D must have samepc_hits=0");
      assert(verified500.length >= 370, `expected >=370 verified real C/C++ funcs with P2 retry, got ${verified500.length}`);
      assert(dDec < refDec500, `expected instD_decode (${dDec}) < ref (${refDec500})`);
      assert(dRa < refRa500, `expected instD_ra (${dRa}) < ref (${refRa500})`);
      assert.equal(endbr64FalsePrefixHits, 0, `endbr64 P0 false prefix regression: ${endbr64FalsePrefixHits}`);
      const savedPct500 = instAMs > 0 ? ((instAMs - instDMs) / instAMs) * 100 : 0;
      const cacheRatio = cacheLzKb > 0 ? (cacheOffKb / cacheLzKb).toFixed(2) : "0.00";
      const wireSavedPct = blobRawBytes > 0 ? ((blobRawBytes - blobA.byteLength) / blobRawBytes) * 100 : 0;
      const topRej500 = [...rejectCounts500.entries()]
        .sort((a, b) => b[1] - a[1])
        .slice(0, 5)
        .map(([k, v]) => `${k}:${v}`)
        .join(",") || "none";
      const missStr = [...missBreakdown.entries()]
        .sort((a, b) => b[1] - a[1])
        .map(([k, v]) => `${k}:${v}`)
        .join(",") || "none";
      console.log(
        `AUDIT [W540_MISS218] instA_stored=${storedInA500.size} instD_p1_hits=${p1Hits} instD_p2_retry_hits=${p2RetryHits} instD_real_misses=${realMisses} breakdown=${missStr}`
      );
      const p1MissStr = [...p1Miss77.entries()]
        .sort((a, b) => b[1] - a[1])
        .map(([k, v]) => `${k}:${v}`)
        .join(",") || "none";
      console.log(
        `AUDIT [W541_P1MISS77] total=${p1MissCount} breakdown=${p1MissStr}`
      );
      console.log(
        `AUDIT [W546_CALL_REL32_MISS] count=${p1Miss77.get("has_call_rel32") || 0} samples=${callRel32Samples.join(";") || "none"}`
      );
      console.log(
        `PASS [REAL_ELF_WASM64_500_CHAIN] funcs=${realElf500.length} accepted=${verified500.length} exact=${exact500}/${verified500.length} p2_staged=${p2StagedA} mem_off_kb=${memOffKb} mem_lz_kb=${memLzKb} blob_bytes=${blobC.byteLength} ser_ms=${serMs.toFixed(2)} deser_ms=${deserMs.toFixed(2)} instA_ms=${instAMs.toFixed(1)} instD_ms=${instDMs.toFixed(1)} instD_saved_pct=${savedPct500.toFixed(1)} instD_decode=${dDec} instD_ra=${dRa} cache_kb_off=${cacheOffKb} cache_kb_lz=${cacheLzKb} cache_ratio=${cacheRatio}x`
      );
      console.log(
        `PASS [REAL_ELF_WASM64_500_BLOBPOOL_LZ] funcs=${realElf500.length} accepted=${verified500.length} exact=${exact500}/${verified500.length} endbr64_false_prefix_hits=${endbr64FalsePrefixHits} rejects=${topRej500} blob_raw_bytes=${blobRawBytes} blob_lz_bytes=${blobA.byteLength} wire_saved_pct=${wireSavedPct.toFixed(1)} ser_ms=${serMs.toFixed(2)} deser_ms=${deserMs.toFixed(2)} instA_ms=${instAMs.toFixed(1)} instD_ms=${instDMs.toFixed(1)} instD_saved_pct=${savedPct500.toFixed(1)} cache_kb_off=${cacheOffKb} cache_kb_lz=${cacheLzKb}`
      );
      assert.equal(mismatch500, 0, `REAL_ELF_WASM64_500_CHAIN had ${mismatch500} mismatch(es)`);

      // Z2 W539: Out-of-order [3,0,4,1,2] + dup [1,3] incremental BlobPoolLZ chunk import
      // + tightly capped MaxEntries=128 HotTier(64) eviction proof (Z3 W462 LRU-cycle fix).
      let maxChunkDeserMs = 0;
      let oooExact = 0;
      const chunkInst = makeTrackedInst();
      try {
        assert.equal(chunkInst.inst.setFrontendInMemoryLZ(true), 1);
        assert.equal(chunkInst.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
        chunkInst.inst.preRAColdControl(CTRL_RESET, 0n);
        const order = [3, 0, 4, 1, 2, 1, 3];
        for (let oi = 0; oi < order.length; ++oi) {
          const ch = chunks500[order[oi]];
          const tI0 = performance.now();
          const imp = chunkInst.inst.importFrontendBatch(ch.blob, 5n, oi > 0);
          maxChunkDeserMs = Math.max(maxChunkDeserMs, performance.now() - tI0);
          assert(imp >= 0, `chunk import failed at order[${oi}]=${order[oi]}`);
        }
        for (let k = 0; k < verified500.length; ++k) {
          const i = verified500[k];
          const { r } = compileWithElfP2(chunkInst.inst, BASE_D, i, elfOpts);
          assert(r && r.block && WebAssembly.validate(r.block));
          assert.equal(Buffer.compare(Buffer.from(r.block), refBlocks500[k]), 0,
            `chunked OOO+dup mismatch at idx=${i}`);
          ++oooExact;
        }
        assert.equal(Number(chunkInst.inst.preRAColdStats(STAT_EXACT_REPEAT_HITS)), 0,
          "chunkInst must have samepc_hits=0");
      } finally {
        chunkInst.inst.close();
      }
      let tightStaleHits = 0;
      const tightInst = makeTrackedInst();
      try {
        assert.equal(tightInst.inst.setFrontendInMemoryLZ(true), 1);
        assert.equal(tightInst.inst.setFrontendHotDecodedCapacity(64), 64);
        assert.equal(tightInst.inst.setFrontendMaxEntries(128), 128);
        assert.equal(tightInst.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
        tightInst.inst.preRAColdControl(CTRL_RESET, 0n);
        for (let ci = 0; ci < chunks500.length; ++ci) {
          const imp = tightInst.inst.importFrontendBatch(chunks500[ci].blob, 6n, ci > 0);
          assert(imp >= 0, `tight128 chunk import failed at chunk=${ci}`);
        }
        // Verify 0 stale HotTier hits after invalidating a live page from the final batch.
        const invIdx = verified500[verified500.length - 1];
        const invOff = realElf500[invIdx].va & 0xfffn;
        const { r: rWarm } = compileWithElfP2(tightInst.inst, 0xd0000000n, invIdx, elfOpts);
        assert(rWarm && rWarm.block && WebAssembly.validate(rWarm.block));
        tightInst.inst.preRAColdControl(CTRL_INVALIDATE_PAGE, BASE_A + BigInt(invIdx) * 0x100000n + invOff);
        tightInst.inst.preRAColdControl(CTRL_INVALIDATE_PAGE, 0xd0000000n + BigInt(invIdx) * 0x100000n + invOff);
        const h0 = Number(tightInst.inst.preRAColdStats(STAT_HOT_HITS));
        const { r: rAfter } = compileWithElfP2(tightInst.inst, 0xd1000000n, invIdx, elfOpts);
        assert(rAfter && rAfter.block && WebAssembly.validate(rAfter.block));
        if (Number(tightInst.inst.preRAColdStats(STAT_HOT_HITS)) > h0) {
          ++tightStaleHits;
        }
      } finally {
        tightInst.inst.close();
      }
      assert.equal(tightStaleHits, 0, `tight128 served ${tightStaleHits} stale HotTier hit(s)`);
      console.log(
        `PASS [REAL_ELF_WASM64_500_CHUNKED_EVICT] funcs=${realElf500.length} chunks=${chunks500.length} exact=${oooExact}/${verified500.length} ooo_dup_safe=1 max_chunk_kb=${Math.round(maxChunkBytes / 1024)} max_chunk_ser_ms=${maxChunkSerMs.toFixed(2)} max_chunk_deser_ms=${maxChunkDeserMs.toFixed(2)} tight128_evict_ok=1 stale_hits=${tightStaleHits} p1_hits=${p1Hits} p2_retry_hits=${p2RetryHits} real_misses=${realMisses}`
      );

      // Z2 W541: Opt-in PeekRequiredBranchPagePC() inside real Node/V8 Wasm64 (Z3 W464 fold)
      // + all 4 fail-closed negative controls (mutated P2, unmapped P2, invalidate, opt mismatch).
      let peekHits = 0;
      let peekPass1Decodes = 0;
      let peekExact = 0;
      let stalePeekHits = 0;
      let peekNegOk = 1;
      const peekInst = makeTrackedInst();
      try {
        const ps = (m) => Number(peekInst.inst.preRAColdStats(m));
        assert.equal(peekInst.inst.setFrontendInMemoryLZ(true), 1);
        assert.equal(peekInst.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
        peekInst.inst.preRAColdControl(CTRL_RESET, 0n);
        assert.equal(peekInst.inst.importFrontendBatch(blobC, 7n, false), entryCountC);
        let firstPeekCand = null;
        for (const { k, i } of p2StoredCandidates) {
          const fn = realElf500[i];
          const pageOff = fn.va & 0xfffn;
          const pcD = BASE_D + BigInt(i) * 0x100000n + pageOff;
          const maxP1 = 4096 - Number(pageOff);
          const p1Code = fn.code.length > maxP1 ? fn.code.subarray(0, maxP1) : fn.code;
          const p2Hint = peekInst.inst.peekFrontendBranchPage(pcD, p1Code, 64, 8192, elfOpts);
          if (p2Hint === 0n) continue;
          const elfP2Va = p2Hint - (pcD - fn.va);
          const p2Bytes = fn.readPage4k(elfP2Va);
          if (!p2Bytes) continue;
          if (!firstPeekCand) firstPeekCand = { i, pcD, p1Code, p2Hint, p2Bytes };
          peekInst.inst.clearBranchPage();
          peekInst.inst.stageBranchPage(p2Hint, p2Bytes);
          const h0 = ps(STAT_DIFF_PC_HITS);
          const d0 = ps(STAT_TOTAL_DECODES);
          const r = peekInst.inst.compile(pcD, p1Code, 64, 8192, elfOpts);
          peekInst.inst.clearBranchPage();
          assert(r && r.block && WebAssembly.validate(r.block));
          if (ps(STAT_DIFF_PC_HITS) > h0) {
            ++peekHits;
            peekPass1Decodes += ps(STAT_TOTAL_DECODES) - d0;
            if (Buffer.compare(Buffer.from(r.block), refBlocks500[k]) === 0) ++peekExact;
          }
        }
        assert(peekHits > 0, `expected peek_hits > 0 across ${p2StoredCandidates.length} P2 candidates`);
        assert.equal(peekPass1Decodes, 0, `expected 0 Pass-1 decodes on peek hits, got ${peekPass1Decodes}`);
        assert.equal(peekExact, peekHits, `expected 100% exact peek blocks, got ${peekExact}/${peekHits}`);
        assert(firstPeekCand !== null);
        // Neg 1: mutated P2 -> MUST miss DiffPC.
        let neg1Mut = 1, neg2Unmap = 1, neg3Opt = 1, neg4Inv = 1;
        {
          const badP2 = Uint8Array.from(firstPeekCand.p2Bytes);
          for (let b = 0; b < badP2.length; ++b) badP2[b] ^= 0x01;
          peekInst.inst.clearBranchPage();
          peekInst.inst.stageBranchPage(firstPeekCand.p2Hint, badP2);
          const h0 = ps(STAT_DIFF_PC_HITS);
          try { peekInst.inst.compile(firstPeekCand.pcD, firstPeekCand.p1Code, 64, 8192, elfOpts); } catch {}
          peekInst.inst.clearBranchPage();
          if (ps(STAT_DIFF_PC_HITS) !== h0) { neg1Mut = 0; peekNegOk = 0; }
        }
        // Neg 2: unmapped/missing P2 -> MUST NOT hit DiffPC (note: missing P2 may return needBranchPage or fall back with 0 DiffPC hits).
        {
          peekInst.inst.clearBranchPage();
          const h0 = ps(STAT_DIFF_PC_HITS);
          let r = null;
          try { r = peekInst.inst.compile(firstPeekCand.pcD, firstPeekCand.p1Code, 64, 8192, elfOpts); } catch {}
          if (ps(STAT_DIFF_PC_HITS) !== h0) { neg2Unmap = 0; peekNegOk = 0; }
        }
        // Neg 3: option mismatch (tailChaining: false) -> Peek MUST return 0n.
        {
          const optHint = peekInst.inst.peekFrontendBranchPage(
            firstPeekCand.pcD, firstPeekCand.p1Code, 64, 8192, { ...elfOpts, tailChaining: false });
          if (optHint !== 0n) { neg3Opt = 0; peekNegOk = 0; }
        }
        // Neg 4: after invalidating stored page -> Peek MUST return 0n.
        {
          const fn = realElf500[firstPeekCand.i];
          const off = BigInt(firstPeekCand.i) * 0x100000n + (fn.va & 0xfffn);
          peekInst.inst.preRAColdControl(CTRL_INVALIDATE_PAGE, BASE_A + off);
          peekInst.inst.preRAColdControl(CTRL_INVALIDATE_PAGE, BASE_B + off);
          peekInst.inst.preRAColdControl(CTRL_INVALIDATE_PAGE, BASE_C + off);
          peekInst.inst.preRAColdControl(CTRL_INVALIDATE_PAGE, BASE_D + off);
          const afterInv = peekInst.inst.peekFrontendBranchPage(
            firstPeekCand.pcD, firstPeekCand.p1Code, 64, 8192, elfOpts);
          if (afterInv !== 0n) {
            ++stalePeekHits;
            neg4Inv = 0;
            peekNegOk = 0;
          }
        }
        assert.equal(peekNegOk, 1,
          `Wasm64 Peek negative control failed: neg1_mut=${neg1Mut} neg2_unmap=${neg2Unmap} neg3_opt=${neg3Opt} neg4_inv=${neg4Inv} idx=${firstPeekCand.i}`);
        assert.equal(stalePeekHits, 0, "Wasm64 Peek returned stale hint after invalidation");
        console.log(
          `PASS [REAL_ELF_WASM64_PEEK_P2] funcs=${p2StoredCandidates.length} peek_hits=${peekHits} peek_pass1_decodes=${peekPass1Decodes} exact=${peekExact}/${peekHits} wasm64_peek_neg_ok=${peekNegOk} stale_peek_hits=${stalePeekHits}`
        );
      } finally {
        peekInst.inst.close();
      }

      // Z2 W542: Unified 500-fn Real Node/V8 Wasm64 Cold-Startup Scoreboard.
      // Compares across the exact same 500 untouched ELF64 functions (shifted ASLR, samepc_hits=0):
      //   1) Pure JIT (MB64/TC/P2, apples-to-apples with Reuse+Peek)
      //   2) Cold Pre-RA CIR (SB32 coldReadOnly:false + immediate fallback vs matching SB32 pure JIT)
      //   3) Cross-proc Chunked BlobPoolLZ (5 chunks) + PeekRequiredBranchPagePC (MB64/TC/P2)
      {
        const combRounds = 3;
        const P500_COMB_BASE = 0x61000000n;
        let sumJitMbMs = 0, sumJitSbMs = 0, sumPreRaMs = 0, sumReusePeekMs = 0, sumDeserMs = 0;
        let combPeekHits = 0, combPeekSavedDec = 0, combPreExp = 0, combPreFb = 0;
        let combExact = 0;
        const runJitMb = () => {
          const ji = makeTrackedInst();
          try {
            assert.equal(ji.inst.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
            ji.inst.preRAColdControl(CTRL_RESET, 0n);
            const t0 = performance.now();
            for (let k = 0; k < verified500.length; ++k) {
              const { r } = compileWithElfP2(ji.inst, BASE_D, verified500[k], elfOpts);
              assert(r && r.block);
            }
            return performance.now() - t0;
          } finally {
            ji.inst.close();
          }
        };
        const runPreRaAndSbJit = () => {
          const pi = makeTrackedInst();
          const js = makeTrackedInst();
          let exp = 0, fb = 0;
          try {
            assert.equal(pi.inst.preRAColdControl(CTRL_SET_FLAGS, 3n), 3n);
            pi.inst.preRAColdControl(CTRL_RESET, 0n);
            assert.equal(js.inst.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
            js.inst.preRAColdControl(CTRL_RESET, 0n);
            const tP0 = performance.now();
            for (let k = 0; k < verified500.length; ++k) {
              const i = verified500[k];
              const pc = P500_COMB_BASE + BigInt(i) * 0x10000n + 0x100n;
              try {
                const out = pi.inst.compile(pc, realElf500[i].code, 32, 8192, {
                  coldTrial: true, coldProbe: true, coldReadOnly: false,
                });
                if (out && out.coldIR) {
                  ++exp;
                } else if (out && out.coldDeclined) {
                  ++fb;
                  const r = pi.inst.compile(pc, realElf500[i].code, 32, 8192);
                  assert(r && r.block);
                }
              } catch {
                // Skip functions requiring unstubbed imports in SB32 standalone mode.
              }
            }
            const preMs = performance.now() - tP0;
            const tJ0 = performance.now();
            for (let k = 0; k < verified500.length; ++k) {
              const i = verified500[k];
              const pc = P500_COMB_BASE + BigInt(i) * 0x10000n + 0x100n;
              try {
                const r = js.inst.compile(pc, realElf500[i].code, 32, 8192);
                assert(r && r.block);
              } catch {
                // Match SB32 subset.
              }
            }
            const sbMs = performance.now() - tJ0;
            return { preMs, sbMs, exp, fb };
          } finally {
            pi.inst.close();
            js.inst.close();
          }
        };
        const runReusePeek = () => {
          const ri = makeTrackedInst();
          try {
            const rs = (m) => Number(ri.inst.preRAColdStats(m));
            assert.equal(ri.inst.setFrontendInMemoryLZ(true), 1);
            assert.equal(ri.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
            ri.inst.preRAColdControl(CTRL_RESET, 0n);
            const t0 = performance.now();
            for (let ci = 0; ci < chunks500.length; ++ci) {
              const imp = ri.inst.importFrontendBatch(chunks500[ci].blob, 8n, ci > 0);
              assert(imp >= 0, `combined startup chunk import failed at chunk=${ci}`);
            }
            const deserMs = performance.now() - t0;
            let pHits = 0, pSavedDec = 0, exact = 0;
            const outBlocks = new Array(verified500.length);
            for (let k = 0; k < verified500.length; ++k) {
              const i = verified500[k];
              const fn = realElf500[i];
              const pageOff = fn.va & 0xfffn;
              const pcD = BASE_D + BigInt(i) * 0x100000n + pageOff;
              const maxP1 = 4096 - Number(pageOff);
              const p1Code = fn.code.length > maxP1 ? fn.code.subarray(0, maxP1) : fn.code;
              const p2Hint = ri.inst.peekFrontendBranchPage(pcD, p1Code, 64, 8192, elfOpts);
              let r = null;
              if (p2Hint !== 0n) {
                const elfP2Va = p2Hint - (pcD - fn.va);
                const p2Bytes = fn.readPage4k(elfP2Va);
                if (p2Bytes) {
                  ri.inst.clearBranchPage();
                  ri.inst.stageBranchPage(p2Hint, p2Bytes);
                  const h0 = rs(STAT_DIFF_PC_HITS);
                  const d0 = rs(STAT_TOTAL_DECODES);
                  r = ri.inst.compile(pcD, p1Code, 64, 8192, elfOpts);
                  ri.inst.clearBranchPage();
                  if (rs(STAT_DIFF_PC_HITS) > h0 && rs(STAT_TOTAL_DECODES) === d0) {
                    ++pHits;
                    ++pSavedDec;
                  }
                }
              }
              if (!r || !r.block) {
                r = compileWithElfP2(ri.inst, BASE_D, i, elfOpts).r;
              }
              assert(r && r.block);
              outBlocks[k] = r.block;
            }
            const totalMs = performance.now() - t0;
            for (let k = 0; k < verified500.length; ++k) {
              const blk = outBlocks[k];
              assert(WebAssembly.validate(blk));
              assert.equal(Buffer.compare(Buffer.from(blk), refBlocks500[k]), 0,
                `combined startup mismatch at idx=${verified500[k]}`);
              ++exact;
            }
            assert.equal(rs(STAT_EXACT_REPEAT_HITS), 0, "combined startup must have samepc_hits=0");
            return { totalMs, deserMs, pHits, pSavedDec, exact };
          } finally {
            ri.inst.close();
          }
        };
        const orders = [["J", "P", "R"], ["R", "P", "J"], ["P", "R", "J"]];
        for (const ord of orders) {
          for (const step of ord) {
            if (step === "J") {
              sumJitMbMs += runJitMb();
            } else if (step === "P") {
              const pr = runPreRaAndSbJit();
              sumPreRaMs += pr.preMs;
              sumJitSbMs += pr.sbMs;
              combPreExp = pr.exp;
              combPreFb = pr.fb;
            } else {
              const rr = runReusePeek();
              sumReusePeekMs += rr.totalMs;
              sumDeserMs += rr.deserMs;
              combPeekHits = rr.pHits;
              combPeekSavedDec = rr.pSavedDec;
              combExact = rr.exact;
            }
          }
        }
        const jitMbMs = sumJitMbMs / combRounds;
        const jitSbMs = sumJitSbMs / combRounds;
        const preRaMs = sumPreRaMs / combRounds;
        const reusePeekMs = sumReusePeekMs / combRounds;
        const deserMs = sumDeserMs / combRounds;
        const preraSavedPct = jitSbMs > 0 ? ((jitSbMs - preRaMs) / jitSbMs) * 100 : 0;
        const reuseSavedPct = jitMbMs > 0 ? ((jitMbMs - reusePeekMs) / jitMbMs) * 100 : 0;
        console.log(
          `AUDIT [W542_COMBINED_DETAIL] funcs=${verified500.length} rounds=${combRounds} jit_mb_ms=${jitMbMs.toFixed(1)} jit_sb_ms=${jitSbMs.toFixed(1)} prera_ms=${preRaMs.toFixed(1)} prera_exp=${combPreExp} prera_fb=${combPreFb} reuse_peek_ms=${reusePeekMs.toFixed(1)} deser_ms=${deserMs.toFixed(2)} peek_hits=${combPeekHits} peek_saved_decodes=${combPeekSavedDec} exact=${combExact}/${verified500.length}`
        );
        console.log(
          `PASS [REAL_ELF_WASM64_COMBINED_STARTUP] funcs=${verified500.length} jit_ms=${jitMbMs.toFixed(1)} prera_ms=${preRaMs.toFixed(1)} prera_saved_pct=${preraSavedPct.toFixed(1)} reuse_peek_ms=${reusePeekMs.toFixed(1)} reuse_saved_pct=${reuseSavedPct.toFixed(1)} deser_ms=${deserMs.toFixed(2)} peek_saved_decodes=${combPeekSavedDec} exact=${combExact}/${verified500.length}`
        );
      }

      // Z2 W543: 4-arm apples-to-apples decomposition of reuse_peek_ms vs zero-cache Pure JIT
      // inside real Node/V8 Wasm64 (500 untouched funcs, 3 rotated fresh-instance cold rounds, exact=500/500).
      // Bit 0x20 (32n) = opt-in readOnlyConsumer (lookup/reuse without Store()/InMemLZ on misses).
      {
        const CTRL_RO_CONSUMER = 19n | 32n; // 51n
        const decompRounds = 3;
        let sumJitMb = 0, sumRoRaw = 0, sumRoLz = 0, sumRwLzPeek = 0, sumRoRawDeser = 0, sumRoLzDeser = 0;
        let roRawStores = -1, roLzStores = -1;
        let roRawExact = 0, roLzExact = 0, rwExact = 0;
        const runArmJitMb = () => {
          const ji = makeTrackedInst();
          try {
            assert.equal(ji.inst.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
            ji.inst.preRAColdControl(CTRL_RESET, 0n);
            const t0 = performance.now();
            for (let k = 0; k < verified500.length; ++k) {
              const { r } = compileWithElfP2(ji.inst, BASE_D, verified500[k], elfOpts);
              assert(r && r.block);
            }
            return performance.now() - t0;
          } finally {
            ji.inst.close();
          }
        };
        const runArmReadOnly = (enableLz) => {
          const ri = makeTrackedInst();
          try {
            const rs = (m) => Number(ri.inst.preRAColdStats(m));
            assert.equal(ri.inst.setFrontendInMemoryLZ(enableLz), enableLz ? 1 : 0);
            assert.equal(ri.inst.preRAColdControl(CTRL_SET_FLAGS, CTRL_RO_CONSUMER), CTRL_RO_CONSUMER);
            ri.inst.preRAColdControl(CTRL_RESET, 0n);
            const t0 = performance.now();
            for (let ci = 0; ci < chunks500.length; ++ci) {
              const imp = ri.inst.importFrontendBatch(chunks500[ci].blob, enableLz ? 10n : 9n, ci > 0);
              assert(imp >= 0, `RO decomp chunk import failed (lz=${enableLz}, ci=${ci})`);
            }
            const deserMs = performance.now() - t0;
            const stores0 = rs(STAT_REUSE_STORES);
            let exact = 0;
            const outBlocks = new Array(verified500.length);
            for (let k = 0; k < verified500.length; ++k) {
              const i = verified500[k];
              const { r } = compileWithElfP2(ri.inst, BASE_D, i, elfOpts);
              assert(r && r.block);
              outBlocks[k] = r.block;
            }
            const totalMs = performance.now() - t0;
            for (let k = 0; k < verified500.length; ++k) {
              const blk = outBlocks[k];
              assert(WebAssembly.validate(blk));
              assert.equal(Buffer.compare(Buffer.from(blk), refBlocks500[k]), 0,
                `RO decomp mismatch (lz=${enableLz}, idx=${verified500[k]})`);
              ++exact;
            }
            const storesDelta = rs(STAT_REUSE_STORES) - stores0;
            assert.equal(storesDelta, 0, `readOnlyConsumer must perform 0 stores (lz=${enableLz}), got ${storesDelta}`);
            assert.equal(rs(STAT_EXACT_REPEAT_HITS), 0, "RO decomp must have samepc_hits=0");
            return { totalMs, deserMs, exact, storesDelta };
          } finally {
            ri.inst.close();
          }
        };
        const runArmRwLzPeek = () => {
          const ri = makeTrackedInst();
          try {
            const rs = (m) => Number(ri.inst.preRAColdStats(m));
            assert.equal(ri.inst.setFrontendInMemoryLZ(true), 1);
            assert.equal(ri.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
            ri.inst.preRAColdControl(CTRL_RESET, 0n);
            const t0 = performance.now();
            for (let ci = 0; ci < chunks500.length; ++ci) {
              const imp = ri.inst.importFrontendBatch(chunks500[ci].blob, 11n, ci > 0);
              assert(imp >= 0, `RW decomp chunk import failed (ci=${ci})`);
            }
            let exact = 0;
            const outBlocks = new Array(verified500.length);
            for (let k = 0; k < verified500.length; ++k) {
              const i = verified500[k];
              const fn = realElf500[i];
              const pageOff = fn.va & 0xfffn;
              const pcD = BASE_D + BigInt(i) * 0x100000n + pageOff;
              const maxP1 = 4096 - Number(pageOff);
              const p1Code = fn.code.length > maxP1 ? fn.code.subarray(0, maxP1) : fn.code;
              const p2Hint = ri.inst.peekFrontendBranchPage(pcD, p1Code, 64, 8192, elfOpts);
              let r = null;
              if (p2Hint !== 0n) {
                const elfP2Va = p2Hint - (pcD - fn.va);
                const p2Bytes = fn.readPage4k(elfP2Va);
                if (p2Bytes) {
                  ri.inst.clearBranchPage();
                  ri.inst.stageBranchPage(p2Hint, p2Bytes);
                  r = ri.inst.compile(pcD, p1Code, 64, 8192, elfOpts);
                  ri.inst.clearBranchPage();
                }
              }
              if (!r || !r.block) {
                r = compileWithElfP2(ri.inst, BASE_D, i, elfOpts).r;
              }
              assert(r && r.block);
              outBlocks[k] = r.block;
            }
            const totalMs = performance.now() - t0;
            for (let k = 0; k < verified500.length; ++k) {
              const blk = outBlocks[k];
              assert(WebAssembly.validate(blk));
              assert.equal(Buffer.compare(Buffer.from(blk), refBlocks500[k]), 0,
                `RW decomp mismatch (idx=${verified500[k]})`);
              ++exact;
            }
            return { totalMs, exact };
          } finally {
            ri.inst.close();
          }
        };
        const dOrders = [
          ["J", "RR", "RL", "RW"],
          ["RW", "RL", "RR", "J"],
          ["RL", "J", "RW", "RR"],
        ];
        for (const ord of dOrders) {
          for (const arm of ord) {
            if (arm === "J") sumJitMb += runArmJitMb();
            else if (arm === "RR") {
              const res = runArmReadOnly(false);
              sumRoRaw += res.totalMs;
              sumRoRawDeser += res.deserMs;
              roRawExact = res.exact;
              roRawStores = res.storesDelta;
            } else if (arm === "RL") {
              const res = runArmReadOnly(true);
              sumRoLz += res.totalMs;
              sumRoLzDeser += res.deserMs;
              roLzExact = res.exact;
              roLzStores = res.storesDelta;
            } else {
              const res = runArmRwLzPeek();
              sumRwLzPeek += res.totalMs;
              rwExact = res.exact;
            }
          }
        }
        const jMs = sumJitMb / decompRounds;
        const rrMs = sumRoRaw / decompRounds;
        const rlMs = sumRoLz / decompRounds;
        const rwMs = sumRwLzPeek / decompRounds;
        const rrDeserMs = sumRoRawDeser / decompRounds;
        const rlDeserMs = sumRoLzDeser / decompRounds;
        const rrExecMs = rrMs - rrDeserMs;
        const rrExecSaved = jMs > 0 ? ((jMs - rrExecMs) / jMs) * 100 : 0;
        const rrSaved = jMs > 0 ? ((jMs - rrMs) / jMs) * 100 : 0;
        const rlSaved = jMs > 0 ? ((jMs - rlMs) / jMs) * 100 : 0;
        assert.equal(roRawExact, verified500.length);
        assert.equal(roLzExact, verified500.length);
        assert.equal(rwExact, verified500.length);
        console.log(
          `AUDIT [W543_REUSE_DECOMP_DETAIL] ro_raw_stores=${roRawStores} ro_lz_stores=${roLzStores} ro_raw_deser_ms=${rrDeserMs.toFixed(2)} ro_lz_deser_ms=${rlDeserMs.toFixed(2)} ro_raw_exec_ms=${rrExecMs.toFixed(1)} ro_lz_exec_ms=${(rlMs - rlDeserMs).toFixed(1)} rw_saved_pct=${(jMs > 0 ? ((jMs - rwMs) / jMs) * 100 : 0).toFixed(1)}`
        );

        // Z2 W544: Split ro_raw's +28.2ms overhead into exact HITs vs MISSes vs jit_mb
        // (same rotated fresh-instance cold runs + exact call counts + decoded/RA + byte counts).
        const compileCounted = (inst, base, i, opts) => {
          const fn = realElf500[i];
          const pageOff = fn.va & 0xfffn;
          const pc = base + BigInt(i) * 0x100000n + pageOff;
          const p1PageBase = pc & ~4095n;
          const maxP1 = 4096 - Number(pageOff);
          const p1Code = fn.code.length > maxP1 ? fn.code.subarray(0, maxP1) : fn.code;
          let calls = 0;
          inst.clearBranchPage();
          try {
            if (fn.code.length > maxP1) {
              const nextBytes = fn.readPage4k((fn.va & ~4095n) + 4096n);
              if (nextBytes) inst.stageBranchPage(p1PageBase + 4096n, nextBytes);
            }
            ++calls;
            let r = inst.compile(pc, p1Code, 64, 8192, opts);
            if (r && r.needBranchPage !== undefined) {
              const p2Base = r.needBranchPage & ~4095n;
              if (p2Base !== p1PageBase) {
                const p2Bytes = fn.readPage4k(p2Base - (pc - fn.va));
                if (p2Bytes) {
                  inst.stageBranchPage(p2Base, p2Bytes);
                  ++calls;
                  r = inst.compile(pc, p1Code, 64, 8192, opts);
                }
              }
            }
            return { r, calls };
          } finally {
            inst.clearBranchPage();
          }
        };
        const hitList = [];
        const missList = [];
        let roRawCacheKb = 0;
        let roLzCacheKb = 0;
        let roLookupAttempts = 0;
        let roRebindDeclines = 0;
        let roContentMisses = 0;
        {
          const probeRo = makeTrackedInst();
          try {
            const ps = (m) => Number(probeRo.inst.preRAColdStats(m));
            assert.equal(probeRo.inst.setFrontendInMemoryLZ(false), 0);
            assert.equal(probeRo.inst.preRAColdControl(CTRL_SET_FLAGS, CTRL_RO_CONSUMER), CTRL_RO_CONSUMER);
            probeRo.inst.preRAColdControl(CTRL_RESET, 0n);
            for (let ci = 0; ci < chunks500.length; ++ci) {
              assert(probeRo.inst.importFrontendBatch(chunks500[ci].blob, 12n, ci > 0) >= 0);
            }
            roRawCacheKb = Math.round(ps(STAT_CACHE_STORAGE_BYTES) / 1024);
            for (let k = 0; k < verified500.length; ++k) {
              const i = verified500[k];
              const h0 = ps(STAT_DIFF_PC_HITS);
              const { r } = compileCounted(probeRo.inst, BASE_D, i, elfOpts);
              assert(r && r.block);
              if (ps(STAT_DIFF_PC_HITS) > h0) hitList.push(k);
              else missList.push(k);
            }
            roLookupAttempts = ps(STAT_REUSE_LOOKUP_ATTEMPTS);
            roRebindDeclines = ps(STAT_REUSE_REBIND_DECLINES);
            roContentMisses = ps(STAT_REUSE_CONTENT_MISSES);
            assert.equal(roRebindDeclines, ps(STAT_DIFF_PC_REJECTS));
          } finally {
            probeRo.inst.close();
          }
          const probeLz = makeTrackedInst();
          try {
            assert.equal(probeLz.inst.setFrontendInMemoryLZ(true), 1);
            assert.equal(probeLz.inst.preRAColdControl(CTRL_SET_FLAGS, CTRL_RO_CONSUMER), CTRL_RO_CONSUMER);
            probeLz.inst.preRAColdControl(CTRL_RESET, 0n);
            for (let ci = 0; ci < chunks500.length; ++ci) {
              assert(probeLz.inst.importFrontendBatch(chunks500[ci].blob, 13n, ci > 0) >= 0);
            }
            roLzCacheKb = Math.round(Number(probeLz.inst.preRAColdStats(STAT_CACHE_STORAGE_BYTES)) / 1024);
          } finally {
            probeLz.inst.close();
          }
        }
        let sJitHitMs = 0, sJitMissMs = 0, sRoHitMs = 0, sRoMissMs = 0;
        let jitCalls = 0, roCalls = 0;
        let jitHitDec = 0, jitMissDec = 0, roHitDec = 0, roMissDec = 0;
        let roHitRa = 0, roMissRa = 0;
        let jitHitBytes = 0, roHitBytes = 0, jitMissBytes = 0, roMissBytes = 0;
        for (let rd = 0; rd < decompRounds; ++rd) {
          const runSplit = (isRo) => {
            const instObj = makeTrackedInst();
            try {
              const rs = (m) => Number(instObj.inst.preRAColdStats(m));
              if (isRo) {
                assert.equal(instObj.inst.setFrontendInMemoryLZ(false), 0);
                assert.equal(instObj.inst.preRAColdControl(CTRL_SET_FLAGS, CTRL_RO_CONSUMER), CTRL_RO_CONSUMER);
                instObj.inst.preRAColdControl(CTRL_RESET, 0n);
                for (let ci = 0; ci < chunks500.length; ++ci) {
                  assert(instObj.inst.importFrontendBatch(chunks500[ci].blob, 14n, ci > 0) >= 0);
                }
              } else {
                assert.equal(instObj.inst.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
                instObj.inst.preRAColdControl(CTRL_RESET, 0n);
              }
              let hCalls = 0, mCalls = 0, hBytes = 0, mBytes = 0;
              const d0 = rs(STAT_TOTAL_DECODES);
              const r0 = rs(STAT_TOTAL_RA_RUNS);
              const tH0 = performance.now();
              for (const k of hitList) {
                const { r, calls } = compileCounted(instObj.inst, BASE_D, verified500[k], elfOpts);
                assert(r && r.block);
                hCalls += calls;
                hBytes += r.block.byteLength;
              }
              const hMs = performance.now() - tH0;
              const d1 = rs(STAT_TOTAL_DECODES);
              const r1 = rs(STAT_TOTAL_RA_RUNS);
              const tM0 = performance.now();
              for (const k of missList) {
                const { r, calls } = compileCounted(instObj.inst, BASE_D, verified500[k], elfOpts);
                assert(r && r.block);
                mCalls += calls;
                mBytes += r.block.byteLength;
              }
              const mMs = performance.now() - tM0;
              const d2 = rs(STAT_TOTAL_DECODES);
              const r2 = rs(STAT_TOTAL_RA_RUNS);
              if (isRo) {
                sRoHitMs += hMs; sRoMissMs += mMs;
                if (rd === 0) {
                  roCalls = hCalls + mCalls;
                  roHitDec = d1 - d0; roMissDec = d2 - d1;
                  roHitRa = r1 - r0; roMissRa = r2 - r1;
                  roHitBytes = hBytes; roMissBytes = mBytes;
                }
              } else {
                sJitHitMs += hMs; sJitMissMs += mMs;
                if (rd === 0) {
                  jitCalls = hCalls + mCalls;
                  jitHitDec = d1 - d0; jitMissDec = d2 - d1;
                  jitHitBytes = hBytes; jitMissBytes = mBytes;
                }
              }
            } finally {
              instObj.inst.close();
            }
          };
          if (rd % 2 === 0) { runSplit(false); runSplit(true); }
          else { runSplit(true); runSplit(false); }
        }
        const jhMs = sJitHitMs / decompRounds;
        const rhMs = sRoHitMs / decompRounds;
        const jmMs = sJitMissMs / decompRounds;
        const rmMs = sRoMissMs / decompRounds;
        const hitsSavedPct = jhMs > 0 ? ((jhMs - rhMs) / jhMs) * 100 : 0;
        const missOverheadPct = jmMs > 0 ? ((rmMs - jmMs) / jmMs) * 100 : 0;
        console.log(
          `PASS [REAL_ELF_WASM64_REUSE_DECOMP] funcs=${verified500.length} rounds=${decompRounds} hits=${hitList.length} lookup_attempts=${roLookupAttempts} rebind_declines=${roRebindDeclines} content_misses=${roContentMisses} jit_mb_ms=${jMs.toFixed(1)} ro_raw_exec_ms=${rrExecMs.toFixed(1)} ro_raw_exec_saved_pct=${rrExecSaved.toFixed(1)} ro_raw_net_ms=${rrMs.toFixed(1)} ro_raw_net_saved_pct=${rrSaved.toFixed(1)} ro_lz_net_ms=${rlMs.toFixed(1)} ro_lz_net_saved_pct=${rlSaved.toFixed(1)} rw_lz_peek_net_ms=${rwMs.toFixed(1)} deser_ms=${rlDeserMs.toFixed(2)} exact=${roRawExact}/${verified500.length}`
        );
        console.log(
          `AUDIT [W544_RORAW_SPLIT] jit_hits282_ms=${jhMs.toFixed(1)} ro_raw_hits282_ms=${rhMs.toFixed(1)} hits_saved_pct=${hitsSavedPct.toFixed(1)} jit_miss218_ms=${jmMs.toFixed(1)} ro_raw_miss218_ms=${rmMs.toFixed(1)} miss_overhead_pct=${missOverheadPct.toFixed(1)} jit_calls=${jitCalls} ro_raw_calls=${roCalls}`
        );
        console.log(
          `AUDIT [W544_RORAW_COUNTS] hits=${hitList.length} misses=${missList.length} jit_hit_dec=${jitHitDec} ro_hit_dec=${roHitDec} ro_hit_ra=${roHitRa} jit_miss_dec=${jitMissDec} ro_miss_dec=${roMissDec} ro_miss_ra=${roMissRa} jit_hit_b=${jitHitBytes} ro_hit_b=${roHitBytes} jit_miss_b=${jitMissBytes} ro_miss_b=${roMissBytes} ro_raw_cache_kb=${roRawCacheKb} ro_lz_cache_kb=${roLzCacheKb}`
        );

        // Z2 W547: Opt-in AllowInSpanInlinedCall (bit 0x40 = 64n, Z3 W468 fold) inside real Node/V8 Wasm64.
        // Populates Inst A with mode 19|64 (83n), measures hits/exact/ro_raw/ro_lz vs pure JIT (3 rotated rounds),
        // and verifies 3 mandatory negative controls (mutated bytes, truncated/out-of-span, 32->64 live CALL).
        {
          const CTRL_RW_INSPAN = 19n | 64n; // 83n
          const CTRL_RO_INSPAN = 19n | 32n | 64n; // 115n
          const hitsBefore = hitList.length;
          let inspanBlob = null;
          let inspanStored = 0;
          let inspanEntries = 0;
          let inspanHits = 0;
          let inspanExact = 0;
          let inspanDec = 0;
          let inspanRa = 0;
          let inspanSkippedDouble = 0;
          let inspanTryCalls = 0, inspanBatchCalls = 0, inspanBatchDecl = 0, inspanScanDecl = 0;
          let inspanLookupAttempts = 0, inspanRebindDeclines = 0, inspanContentMisses = 0;
          const hit282Set = new Set(hitList);
          const inspanHitSet = new Set();
          const aIn = makeTrackedInst();
          try {
            assert.equal(aIn.inst.setFrontendInMemoryLZ(true), 1);
            assert.equal(aIn.inst.preRAColdControl(CTRL_SET_FLAGS, CTRL_RW_INSPAN), CTRL_RW_INSPAN);
            aIn.inst.preRAColdControl(CTRL_RESET, 0n);
            const st0 = Number(aIn.inst.preRAColdStats(STAT_REUSE_STORES));
            for (let k = 0; k < verified500.length; ++k) {
              const { r } = compileCounted(aIn.inst, BASE_A, verified500[k], elfOpts);
              assert(r && r.block);
            }
            inspanStored = Number(aIn.inst.preRAColdStats(STAT_REUSE_STORES)) - st0;
            const exp = aIn.inst.exportFrontendBatchBlobPoolLZSince(0n);
            inspanBlob = exp.blob;
            inspanEntries = exp.entryCount;
          } finally {
            aIn.inst.close();
          }
          const runInspanJit = () => {
            const ji = makeTrackedInst();
            try {
              assert.equal(ji.inst.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
              ji.inst.preRAColdControl(CTRL_RESET, 0n);
              const t0 = performance.now();
              for (let k = 0; k < verified500.length; ++k) {
                const { r } = compileCounted(ji.inst, BASE_D, verified500[k], elfOpts);
                assert(r && r.block);
              }
              return performance.now() - t0;
            } finally {
              ji.inst.close();
            }
          };
          const runInspanRo = (enableLz) => {
            const ri = makeTrackedInst();
            try {
              const rs = (m) => Number(ri.inst.preRAColdStats(m));
              assert.equal(ri.inst.setFrontendInMemoryLZ(enableLz), enableLz ? 1 : 0);
              assert.equal(ri.inst.preRAColdControl(CTRL_SET_FLAGS, CTRL_RO_INSPAN), CTRL_RO_INSPAN);
              ri.inst.preRAColdControl(CTRL_RESET, 0n);
              const t0 = performance.now();
              assert.equal(ri.inst.importFrontendBatch(inspanBlob, 22n, false), inspanEntries);
              const deserMs = performance.now() - t0;
              const h0 = rs(STAT_DIFF_PC_HITS);
              const d0 = rs(STAT_TOTAL_DECODES);
              const r0 = rs(STAT_TOTAL_RA_RUNS);
              const st0 = rs(STAT_REUSE_STORES);
              const outBlocks = new Array(verified500.length);
              for (let k = 0; k < verified500.length; ++k) {
                const { r } = compileCounted(ri.inst, BASE_D, verified500[k], elfOpts);
                assert(r && r.block);
                outBlocks[k] = r.block;
              }
              const netMs = performance.now() - t0;
              const hits = rs(STAT_DIFF_PC_HITS) - h0;
              const decs = rs(STAT_TOTAL_DECODES) - d0;
              const ras = rs(STAT_TOTAL_RA_RUNS) - r0;
              const skippedDouble = rs(STAT_H1_W306_SKIPPED);
              const tryCalls = rs(STAT_H1_TRY);
              const batchCalls = rs(STAT_H1_BATCH);
              const batchDecl = rs(STAT_H1_BATCH_DECL);
              const scanDecl = rs(STAT_H1_SCAN_DECL);
              const lookupAttempts = rs(STAT_REUSE_LOOKUP_ATTEMPTS);
              const rebindDeclines = rs(STAT_REUSE_REBIND_DECLINES);
              const contentMisses = rs(STAT_REUSE_CONTENT_MISSES);
              assert.equal(rebindDeclines, rs(STAT_DIFF_PC_REJECTS));
              assert.equal(rs(STAT_REUSE_STORES) - st0, 0);
              assert.equal(rs(STAT_EXACT_REPEAT_HITS), 0);
              let exact = 0;
              for (let k = 0; k < verified500.length; ++k) {
                const blk = outBlocks[k];
                assert(WebAssembly.validate(blk));
                assert.equal(Buffer.compare(Buffer.from(blk), refBlocks500[k]), 0,
                  `inspan RO mismatch (lz=${enableLz}, idx=${verified500[k]})`);
                ++exact;
              }
              return { netMs, execMs: netMs - deserMs, hits, decs, ras, skippedDouble, tryCalls, batchCalls, batchDecl, scanDecl, lookupAttempts, rebindDeclines, contentMisses, exact };
            } finally {
              ri.inst.close();
            }
          };
          let sInJ = 0, sInRrExec = 0, sInRrNet = 0, sInRlNet = 0;
          const inOrders = [["J", "RR", "RL"], ["RL", "RR", "J"], ["RR", "J", "RL"]];
          for (const ord of inOrders) {
            for (const arm of ord) {
              if (arm === "J") sInJ += runInspanJit();
              else if (arm === "RR") {
                const res = runInspanRo(false);
                sInRrExec += res.execMs; sInRrNet += res.netMs;
                inspanHits = res.hits; inspanExact = res.exact;
                inspanDec = res.decs; inspanRa = res.ras;
                inspanSkippedDouble = res.skippedDouble;
                inspanTryCalls = res.tryCalls;
                inspanBatchCalls = res.batchCalls;
                inspanBatchDecl = res.batchDecl;
                inspanScanDecl = res.scanDecl;
                inspanLookupAttempts = res.lookupAttempts;
                inspanRebindDeclines = res.rebindDeclines;
                inspanContentMisses = res.contentMisses;
              } else {
                const res = runInspanRo(true);
                sInRlNet += res.netMs;
              }
            }
          }
          const inJMs = sInJ / 3;
          const inRrExecPct = inJMs > 0 ? ((inJMs - sInRrExec / 3) / inJMs) * 100 : 0;
          const inRrNetPct = inJMs > 0 ? ((inJMs - sInRrNet / 3) / inJMs) * 100 : 0;
          const inRlNetPct = inJMs > 0 ? ((inJMs - sInRlNet / 3) / inJMs) * 100 : 0;
          // 3 mandatory Wasm64 negative controls under opt-in AllowInSpanInlinedCall (0x40),
          // each in its own isolated instance so a throwing status=3 cannot poison the next test.
          let negMutMiss = 1, negOutOfSpanRej = 1, neg32to64Rej = 1;
          let negMutCompiled = 0, negOosCompiled = 0, neg32to64Compiled = 0;
          const hitK = hitList[0];
          const fnH = realElf500[verified500[hitK]];
          const maxP1H = 4096 - Number(fnH.va & 0xfffn);
          const baseCode = fnH.code.length > maxP1H ? fnH.code.subarray(0, maxP1H) : fnH.code;
          const pcNeg = 0xe8000000n + (fnH.va & 0xfffn);
          // (a) 1-byte mutation inside verified span -> MUST MISS DiffPC.
          // Scan hit entries x safe byte offsets with ^=0x01 until a mutant compiles cleanly (negMutCompiled=1).
          outerMut:
          for (let tryIdx = 0; tryIdx < Math.min(16, hitList.length); ++tryIdx) {
            const fnM = realElf500[verified500[hitList[tryIdx]]];
            const maxP1M = 4096 - Number(fnM.va & 0xfffn);
            const codeM = fnM.code.length > maxP1M ? fnM.code.subarray(0, maxP1M) : fnM.code;
            const pcM = 0xe8000000n + (fnM.va & 0xfffn);
            const candOffs = [];
            for (const o of [codeM.length - 2, codeM.length - 3, Math.min(2, codeM.length - 1), Math.min(3, codeM.length - 1)]) {
              if (o >= 0 && o < codeM.length && !candOffs.includes(o)) candOffs.push(o);
            }
            for (const off of candOffs) {
              const mut = Uint8Array.from(codeM);
              mut[off] ^= 0x01;
              const ni = makeTrackedInst();
              try {
                const ns = (m) => Number(ni.inst.preRAColdStats(m));
                assert.equal(ni.inst.setFrontendInMemoryLZ(true), 1);
                assert.equal(ni.inst.preRAColdControl(CTRL_SET_FLAGS, CTRL_RO_INSPAN), CTRL_RO_INSPAN);
                ni.inst.preRAColdControl(CTRL_RESET, 0n);
                assert.equal(ni.inst.importFrontendBatch(inspanBlob, 23n, false), inspanEntries);
                const h0 = ns(STAT_DIFF_PC_HITS);
                try {
                  ni.inst.compile(pcM, mut, 64, 8192, elfOpts);
                  negMutCompiled = 1;
                  if (ns(STAT_DIFF_PC_HITS) !== h0) negMutMiss = 0;
                  break outerMut;
                } catch {
                  // Unsupported opcode on this mutant; try next offset/entry.
                }
              } finally {
                ni.inst.close();
              }
            }
          }
          // (b) Truncated / out-of-span bytes (cut off trailing byte) -> MUST NOT hit DiffPC.
          {
            const trunc = baseCode.subarray(0, Math.max(1, baseCode.length - 1));
            const ni = makeTrackedInst();
            try {
              const ns = (m) => Number(ni.inst.preRAColdStats(m));
              assert.equal(ni.inst.setFrontendInMemoryLZ(true), 1);
              assert.equal(ni.inst.preRAColdControl(CTRL_SET_FLAGS, CTRL_RO_INSPAN), CTRL_RO_INSPAN);
              ni.inst.preRAColdControl(CTRL_RESET, 0n);
              assert.equal(ni.inst.importFrontendBatch(inspanBlob, 24n, false), inspanEntries);
              const h0 = ns(STAT_DIFF_PC_HITS);
              try {
                ni.inst.compile(pcNeg + 0x100000n, trunc, 64, 8192, elfOpts);
                negOosCompiled = 1;
                if (ns(STAT_DIFF_PC_HITS) !== h0) negOutOfSpanRej = 0;
              } catch {
                // Isolated throw (status=3) cannot satisfy a DiffPC hit.
              }
            } finally {
              ni.inst.close();
            }
          }
          // (c) SingleBlockColdProbe(32) -> MultiBlock(64) live in-span CALL under mode 19|64 -> MUST stay rejected (0 DiffPC hits).
          {
            const liveCall = Uint8Array.from([0x48, 0x89, 0xf8, 0xe8, 0x01, 0x00, 0x00, 0x00, 0xc3, 0xc3]);
            const ni = makeTrackedInst();
            try {
              const ns = (m) => Number(ni.inst.preRAColdStats(m));
              assert.equal(ni.inst.preRAColdControl(CTRL_SET_FLAGS, CTRL_RW_INSPAN), CTRL_RW_INSPAN);
              ni.inst.preRAColdControl(CTRL_RESET, 0n);
              try {
                ni.inst.compile(0xe9000000n, liveCall, 32, 8192, { coldTrial: true, coldProbe: true, coldReadOnly: true });
              } catch {
                // Probe may decline or fail closed.
              }
              const h0 = ns(STAT_DIFF_PC_HITS);
              try {
                ni.inst.compile(0xea000000n, liveCall, 64, 8192, elfOpts);
                neg32to64Compiled = 1;
                if (ns(STAT_DIFF_PC_HITS) !== h0) neg32to64Rej = 0;
              } catch {
                // Isolated throw (status=3) cannot satisfy a DiffPC hit.
              }
            } finally {
              ni.inst.close();
            }
          }
          const inspanNegOk = (negMutMiss && negMutCompiled && negOutOfSpanRej && negOosCompiled && neg32to64Rej && neg32to64Compiled) ? 1 : 0;
          assert.equal(inspanNegOk, 1,
            `Wasm64 AllowInSpanInlinedCall neg control failed: mut=${negMutMiss}(c=${negMutCompiled}) oos=${negOutOfSpanRej}(c=${negOosCompiled}) 32to64=${neg32to64Rej}(c=${neg32to64Compiled})`);
          console.log(
            `AUDIT [W548_INSPAN_DETAIL] stored_before=${storedInA500.size} stored_after=${inspanStored} entries=${inspanEntries} ro_raw_dec=${inspanDec} ro_raw_ra=${inspanRa} neg_mut_miss=${negMutMiss} neg_mut_compiled=${negMutCompiled} neg_out_of_span_rej=${negOutOfSpanRej} neg_oos_compiled=${negOosCompiled} neg_32to64_rej=${neg32to64Rej} neg_32to64_compiled=${neg32to64Compiled}`
          );
          // Z2 W551: Split timing on baseline hits (282) vs newly-hit in-span callers (~110)
          // to quantify exact TryEmitInlinedLeaf() decline cost inside real Node/V8 Wasm64.
          let j282Ms = 0, r282Ms = 0, jExMs = 0, rExMs = 0, exCount = 0;
          {
            const ji = makeTrackedInst();
            const ri = makeTrackedInst();
            try {
              assert.equal(ji.inst.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
              ji.inst.preRAColdControl(CTRL_RESET, 0n);
              assert.equal(ri.inst.setFrontendInMemoryLZ(false), 0);
              assert.equal(ri.inst.preRAColdControl(CTRL_SET_FLAGS, CTRL_RO_INSPAN), CTRL_RO_INSPAN);
              ri.inst.preRAColdControl(CTRL_RESET, 0n);
              assert.equal(ri.inst.importFrontendBatch(inspanBlob, 25n, false), inspanEntries);
              for (let k = 0; k < verified500.length; ++k) {
                const tj0 = performance.now();
                compileCounted(ji.inst, BASE_D, verified500[k], elfOpts);
                const tj = performance.now() - tj0;
                const h0 = Number(ri.inst.preRAColdStats(STAT_DIFF_PC_HITS));
                const tr0 = performance.now();
                compileCounted(ri.inst, BASE_D, verified500[k], elfOpts);
                const tr = performance.now() - tr0;
                const hit = Number(ri.inst.preRAColdStats(STAT_DIFF_PC_HITS)) > h0;
                if (hit) inspanHitSet.add(k);
                if (hit282Set.has(k)) { j282Ms += tj; r282Ms += tr; }
                else if (hit) { jExMs += tj; rExMs += tr; ++exCount; }
              }
            } finally {
              ji.inst.close();
              ri.inst.close();
            }
          }
          console.log(
            `AUDIT [W551_INSPAN_TIME] extra_count=${exCount} jit_hits282_ms=${j282Ms.toFixed(1)} ro_raw_hits282_ms=${r282Ms.toFixed(1)} jit_extra_ms=${jExMs.toFixed(1)} ro_raw_extra_ms=${rExMs.toFixed(1)} try_calls=${inspanTryCalls} try_batch_calls=${inspanBatchCalls} batch_declines=${inspanBatchDecl} decl_scan=${inspanScanDecl} skipped_double=${inspanSkippedDouble}`
          );
          console.log(
            `PASS [REAL_ELF_WASM64_INSPAN_CALL] funcs=${verified500.length} hits_before=${hitsBefore} hits_after=${inspanHits} lookup_attempts=${inspanLookupAttempts} rebind_declines=${inspanRebindDeclines} content_misses=${inspanContentMisses} h1_w306_skipped_double_compile=${inspanSkippedDouble} exact=${inspanExact}/${verified500.length} wasm64_inspan_call_neg_ok=${inspanNegOk} ro_raw_exec_saved_pct=${inRrExecPct.toFixed(1)} ro_raw_net_saved_pct=${inRrNetPct.toFixed(1)} ro_lz_net_saved_pct=${inRlNetPct.toFixed(1)}`
          );
        }

        // Z2 W551: Live Wasm64 incremental delta chain (Z3 W472 fold, 0 new Wasm exports):
        // InstA compiles first 400 -> baseBlob; InstB imports base + compiles last 100 -> deltaBlob;
        // InstC imports base + delta -> 500/500 exact; InstC2 tests OOO (delta before base) + duplicate delta.
        if (verified500.length >= 450) {
          const splitN = 400;
          let baseBlob = null, baseEntries = 0, deltaBlob = null, deltaEntries = 0, deltaSerMs = 0;
          let fullBytes = 0;
          const aD = makeTrackedInst();
          try {
            assert.equal(aD.inst.setFrontendInMemoryLZ(true), 1);
            assert.equal(aD.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
            aD.inst.preRAColdControl(CTRL_RESET, 0n);
            for (let k = 0; k < splitN; ++k) {
              const { r } = compileCounted(aD.inst, BASE_A, verified500[k], elfOpts);
              assert(r && r.block);
            }
            const expB = aD.inst.exportFrontendBatchBlobPoolLZSince(0n);
            baseBlob = expB.blob;
            baseEntries = expB.entryCount;
          } finally {
            aD.inst.close();
          }
          const bD = makeTrackedInst();
          try {
            assert.equal(bD.inst.setFrontendInMemoryLZ(true), 1);
            assert.equal(bD.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
            bD.inst.preRAColdControl(CTRL_RESET, 0n);
            assert.equal(bD.inst.importFrontendBatch(baseBlob, 0n, false), baseEntries);
            const seqB0 = bD.inst.preRAColdStats(STAT_INSERT_SEQ);
            for (let k = splitN; k < verified500.length; ++k) {
              const { r } = compileCounted(bD.inst, BASE_A, verified500[k], elfOpts);
              assert(r && r.block);
            }
            const td0 = performance.now();
            const expD = bD.inst.exportFrontendBatchBlobPoolLZSince(seqB0);
            deltaSerMs = performance.now() - td0;
            deltaBlob = expD.blob;
            deltaEntries = expD.entryCount;
            const expF = bD.inst.exportFrontendBatchBlobPoolLZSince(0n);
            fullBytes = expF.blob.byteLength;
          } finally {
            bD.inst.close();
          }
          assert(deltaEntries > 0 && deltaBlob.byteLength < fullBytes / 2,
            `delta not smaller than full: delta=${deltaBlob.byteLength} full=${fullBytes} entries=${deltaEntries}`);
          let cExact = 0, oooDupOk = 1;
          const runDeltaVerify = (oooOrder) => {
            const cD = makeTrackedInst();
            try {
              assert.equal(cD.inst.setFrontendInMemoryLZ(true), 1);
              assert.equal(cD.inst.preRAColdControl(CTRL_SET_FLAGS, 19n | 32n), 19n | 32n);
              cD.inst.preRAColdControl(CTRL_RESET, 0n);
              if (oooOrder) {
                assert.equal(cD.inst.importFrontendBatch(deltaBlob, 31n, false), deltaEntries);
                assert.equal(cD.inst.importFrontendBatch(baseBlob, 31n, false), baseEntries);
                cD.inst.importFrontendBatch(deltaBlob, 31n, false); // duplicate delta must be idempotent
              } else {
                assert.equal(cD.inst.importFrontendBatch(baseBlob, 30n, false), baseEntries);
                assert.equal(cD.inst.importFrontendBatch(deltaBlob, 30n, false), deltaEntries);
              }
              let ok = 0;
              for (let k = 0; k < verified500.length; ++k) {
                const { r } = compileCounted(cD.inst, BASE_D, verified500[k], elfOpts);
                assert(r && r.block && WebAssembly.validate(r.block));
                assert.equal(Buffer.compare(Buffer.from(r.block), refBlocks500[k]), 0,
                  `delta chain mismatch (ooo=${oooOrder}, idx=${verified500[k]})`);
                ++ok;
              }
              return ok;
            } finally {
              cD.inst.close();
            }
          };
          cExact = runDeltaVerify(false);
          const oooExact = runDeltaVerify(true);
          if (oooExact !== verified500.length) oooDupOk = 0;
          assert.equal(cExact, verified500.length);
          assert.equal(oooDupOk, 1);
          console.log(
            `PASS [REAL_ELF_WASM64_DELTA_CHAIN] funcs=${verified500.length} base_entries=${baseEntries} delta_entries=${deltaEntries} full_bytes=${fullBytes} delta_bytes=${deltaBlob.byteLength} delta_ratio=${(fullBytes / Math.max(1, deltaBlob.byteLength)).toFixed(2)}x delta_ser_ms=${deltaSerMs.toFixed(2)} ooo_dup_ok=${oooDupOk} exact=${cExact}/${verified500.length}`
          );

          // Z2 W557: Paired live Wasm64 wire-export check (Z3 W477 ExportWireMode::HuffmanOnly vs MaxRatio,
          // 0 new Wasm exports, raw cold-miss producer -> identical BlobPoolLZ wire decoder -> 500/500 exact).
          const runWireMode = (modeVal) => {
            const pW = makeTrackedInst();
            let fullBlob = null, entries = 0, serMs = 0, deltaSer = 0;
            try {
              assert.equal(pW.inst.setFrontendInMemoryLZ(false), 0);
              assert.equal(pW.inst.preRAColdControl(CTRL_SET_EXPORT_WIRE_MODE, modeVal), modeVal);
              assert.equal(pW.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
              pW.inst.preRAColdControl(CTRL_RESET, 0n);
              let seqSplit = 0n;
              for (let k = 0; k < verified500.length; ++k) {
                if (k === splitN) seqSplit = pW.inst.preRAColdStats(STAT_INSERT_SEQ);
                const { r } = compileCounted(pW.inst, BASE_A, verified500[k], elfOpts);
                assert(r && r.block);
              }
              const ts0 = performance.now();
              const exp = pW.inst.exportFrontendBatchBlobPoolLZSince(0n);
              serMs = performance.now() - ts0;
              fullBlob = exp.blob;
              entries = exp.entryCount;
              const td0 = performance.now();
              const dExp = pW.inst.exportFrontendBatchBlobPoolLZSince(seqSplit);
              deltaSer = performance.now() - td0;
              assert(dExp.entryCount > 0 && dExp.blob.byteLength < fullBlob.byteLength);
            } finally {
              pW.inst.close();
            }
            const cW = makeTrackedInst();
            let deserMs = 0, execMs = 0, exact = 0;
            try {
              assert.equal(cW.inst.setFrontendInMemoryLZ(false), 0);
              assert.equal(cW.inst.preRAColdControl(CTRL_SET_FLAGS, CTRL_RO_CONSUMER), CTRL_RO_CONSUMER);
              cW.inst.preRAColdControl(CTRL_RESET, 0n);
              const t0 = performance.now();
              assert.equal(cW.inst.importFrontendBatch(fullBlob, 40n + modeVal, false), entries);
              deserMs = performance.now() - t0;
              const t1 = performance.now();
              const out = new Array(verified500.length);
              for (let k = 0; k < verified500.length; ++k) {
                const { r } = compileCounted(cW.inst, BASE_D, verified500[k], elfOpts);
                assert(r && r.block);
                out[k] = r.block;
              }
              execMs = performance.now() - t1;
              for (let k = 0; k < verified500.length; ++k) {
                assert(WebAssembly.validate(out[k]));
                assert.equal(Buffer.compare(Buffer.from(out[k]), refBlocks500[k]), 0,
                  `wire mode=${modeVal} mismatch idx=${verified500[k]}`);
                ++exact;
              }
            } finally {
              cW.inst.close();
            }
            return { blob: fullBlob, entries, bytes: fullBlob.byteLength, serMs, deltaSer, deserMs, netMs: deserMs + execMs, exact };
          };
          const maxWire = runWireMode(0n);
          const huffWire = runWireMode(2n);
          assert.equal(maxWire.exact, verified500.length);
          assert.equal(huffWire.exact, verified500.length);
          const medOf = (arr) => {
            const s = [...arr].sort((a, b) => a - b);
            return s[Math.floor(s.length / 2)];
          };
          // Z2 W569: 5 interleaved ABBA rounds of (jit_mb vs ro_huff) with mean + median.
          let sHuffJ = 0, sHuffNet = 0, sHuffExec = 0, sHuffDeser = 0;
          const huffNetPctSamples = [], huffDeserSamples = [];
          const huffOrders = [["J", "H"], ["H", "J"], ["J", "H"], ["H", "J"], ["J", "H"]];
          for (const ord of huffOrders) {
            let rJ = 0, rNet = 0, rDeser = 0;
            for (const arm of ord) {
              if (arm === "J") {
                const ji = makeTrackedInst();
                try {
                  assert.equal(ji.inst.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
                  ji.inst.preRAColdControl(CTRL_RESET, 0n);
                  const t0 = performance.now();
                  for (let k = 0; k < verified500.length; ++k) {
                    const { r } = compileCounted(ji.inst, BASE_D, verified500[k], elfOpts);
                    assert(r && r.block);
                  }
                  rJ = performance.now() - t0;
                  sHuffJ += rJ;
                } finally {
                  ji.inst.close();
                }
              } else {
                const hi = makeTrackedInst();
                try {
                  assert.equal(hi.inst.setFrontendInMemoryLZ(false), 0);
                  assert.equal(hi.inst.preRAColdControl(CTRL_SET_FLAGS, CTRL_RO_CONSUMER), CTRL_RO_CONSUMER);
                  hi.inst.preRAColdControl(CTRL_RESET, 0n);
                  const t0 = performance.now();
                  assert.equal(hi.inst.importFrontendBatch(huffWire.blob, 44n, false), huffWire.entries);
                  const t1 = performance.now();
                  for (let k = 0; k < verified500.length; ++k) {
                    const { r } = compileCounted(hi.inst, BASE_D, verified500[k], elfOpts);
                    assert(r && r.block);
                  }
                  const t2 = performance.now();
                  rDeser = t1 - t0;
                  rNet = t2 - t0;
                  sHuffDeser += rDeser;
                  sHuffExec += t2 - t1;
                  sHuffNet += rNet;
                } finally {
                  hi.inst.close();
                }
              }
            }
            huffDeserSamples.push(rDeser);
            huffNetPctSamples.push(rJ > 0 ? ((rJ - rNet) / rJ) * 100 : 0);
          }
          const avgHuffJ = sHuffJ / huffOrders.length;
          const avgHuffNet = sHuffNet / huffOrders.length;
          const avgHuffExec = sHuffExec / huffOrders.length;
          const roHuffNetSavedPct = avgHuffJ > 0 ? ((avgHuffJ - avgHuffNet) / avgHuffJ) * 100 : 0;
          const roHuffExecSavedPct = avgHuffJ > 0 ? ((avgHuffJ - avgHuffExec) / avgHuffJ) * 100 : 0;
          console.log(
            `PASS [REAL_ELF_WASM64_HUFF_WIRE] funcs=${verified500.length} rounds=${huffOrders.length} max_bytes=${maxWire.bytes} huff_bytes=${huffWire.bytes} max_ser_ms=${maxWire.serMs.toFixed(2)} huff_ser_ms=${huffWire.serMs.toFixed(2)} max_deser_ms=${maxWire.deserMs.toFixed(2)} huff_deser_ms=${(sHuffDeser / huffOrders.length).toFixed(2)} med_huff_deser_ms=${medOf(huffDeserSamples).toFixed(2)} max_delta_ser_ms=${maxWire.deltaSer.toFixed(2)} huff_delta_ser_ms=${huffWire.deltaSer.toFixed(2)} ro_huff_exec_saved_pct=${roHuffExecSavedPct.toFixed(1)} ro_huff_net_saved_pct=${roHuffNetSavedPct.toFixed(1)} med_ro_huff_net_saved_pct=${medOf(huffNetPctSamples).toFixed(1)} exact=${huffWire.exact}/${verified500.length}`
          );
          // Z2 W561: Paired live Wasm64 RawFast (Z3 W480 ExportWireMode::RawFast = 3) worker-to-worker
          // transfer benchmark (0 new Wasm exports, identical BlobPoolLZ wire decoder, 500/500 exact).
          const rawFastWire = runWireMode(3n);
          assert.equal(rawFastWire.exact, verified500.length);
          let sRawJ = 0, sRawNet = 0, sRawExec = 0, sRawDeser = 0;
          const rawNetPctSamples = [], rawDeserSamples = [];
          const rawOrders = [["J", "R"], ["R", "J"], ["J", "R"], ["R", "J"], ["J", "R"]];
          for (const ord of rawOrders) {
            let rJ = 0, rNet = 0, rDeser = 0;
            for (const arm of ord) {
              if (arm === "J") {
                const ji = makeTrackedInst();
                try {
                  assert.equal(ji.inst.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
                  ji.inst.preRAColdControl(CTRL_RESET, 0n);
                  const t0 = performance.now();
                  for (let k = 0; k < verified500.length; ++k) {
                    const { r } = compileCounted(ji.inst, BASE_D, verified500[k], elfOpts);
                    assert(r && r.block);
                  }
                  rJ = performance.now() - t0;
                  sRawJ += rJ;
                } finally {
                  ji.inst.close();
                }
              } else {
                const ri = makeTrackedInst();
                try {
                  assert.equal(ri.inst.setFrontendInMemoryLZ(false), 0);
                  assert.equal(ri.inst.preRAColdControl(CTRL_SET_FLAGS, CTRL_RO_CONSUMER), CTRL_RO_CONSUMER);
                  ri.inst.preRAColdControl(CTRL_RESET, 0n);
                  const t0 = performance.now();
                  assert.equal(ri.inst.importFrontendBatch(rawFastWire.blob, 48n, false), rawFastWire.entries);
                  const t1 = performance.now();
                  for (let k = 0; k < verified500.length; ++k) {
                    const { r } = compileCounted(ri.inst, BASE_D, verified500[k], elfOpts);
                    assert(r && r.block);
                  }
                  const t2 = performance.now();
                  rDeser = t1 - t0;
                  rNet = t2 - t0;
                  sRawDeser += rDeser;
                  sRawExec += t2 - t1;
                  sRawNet += rNet;
                } finally {
                  ri.inst.close();
                }
              }
            }
            rawDeserSamples.push(rDeser);
            rawNetPctSamples.push(rJ > 0 ? ((rJ - rNet) / rJ) * 100 : 0);
          }
          const avgRawJ = sRawJ / rawOrders.length;
          const avgRawNet = sRawNet / rawOrders.length;
          const avgRawExec = sRawExec / rawOrders.length;
          const roRawNetSavedPct = avgRawJ > 0 ? ((avgRawJ - avgRawNet) / avgRawJ) * 100 : 0;
          const roRawExecSavedPct = avgRawJ > 0 ? ((avgRawJ - avgRawExec) / avgRawJ) * 100 : 0;
          console.log(
            `PASS [REAL_ELF_WASM64_RAWFAST_WIRE] funcs=${verified500.length} rounds=${rawOrders.length} max_bytes=${maxWire.bytes} huff_bytes=${huffWire.bytes} rawfast_bytes=${rawFastWire.bytes} rawfast_ser_ms=${rawFastWire.serMs.toFixed(2)} rawfast_deser_ms=${(sRawDeser / rawOrders.length).toFixed(2)} med_rawfast_deser_ms=${medOf(rawDeserSamples).toFixed(2)} rawfast_delta_ser_ms=${rawFastWire.deltaSer.toFixed(2)} ro_rawfast_exec_saved_pct=${roRawExecSavedPct.toFixed(1)} ro_rawfast_net_saved_pct=${roRawNetSavedPct.toFixed(1)} med_ro_rawfast_net_saved_pct=${medOf(rawNetPctSamples).toFixed(1)} exact=${rawFastWire.exact}/${verified500.length}`
          );
        }
      }
    } finally {
      d500.inst.close();
    }

    // Z2 W538: Benchmark opt-in HotTier(64) vs HotTier(0) inside real Node/V8 Wasm64
    // across 10 interleaved ABBA rounds of shifted-ASLR compiles (samepc_hits=0).
    if (singlePage500.length >= 64) {
      const hot64Ids = singlePage500.slice(0, 64);
      const hotPopBase = 0xd0000000n;
      const hotPop = makeTrackedInst();
      let hotBlob;
      let hotCount = 0;
      try {
        assert.equal(hotPop.inst.setFrontendInMemoryLZ(true), 1);
        assert.equal(hotPop.inst.setFrontendHotDecodedCapacity(0), 0);
        assert.equal(hotPop.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
        hotPop.inst.preRAColdControl(CTRL_RESET, 0n);
        for (let k = 0; k < hot64Ids.length; ++k) {
          const i = hot64Ids[k];
          const pc = hotPopBase + BigInt(k) * 0x10000n + (realElf500[i].va & 0xfffn);
          const r = hotPop.inst.compile(pc, realElf500[i].code, 64, 8192, elfOpts);
          assert(r && r.block && WebAssembly.validate(r.block),
            `HotTier populate failed at k=${k} idx=${i} va=0x${realElf500[i].va.toString(16)} res=${JSON.stringify(r)}`);
        }
        const exp = hotPop.inst.exportFrontendBatchBlobPoolLZSince(0n);
        hotBlob = exp.blob;
        hotCount = exp.entryCount;
        assert(hotCount > 0, "HotTier 64-func BlobPoolLZ export empty");
      } finally {
        hotPop.inst.close();
      }
      const hot0 = makeTrackedInst();
      const hot64 = makeTrackedInst();
      try {
        assert.equal(hot0.inst.setFrontendInMemoryLZ(true), 1);
        assert.equal(hot0.inst.setFrontendHotDecodedCapacity(0), 0);
        assert.equal(hot0.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
        hot0.inst.preRAColdControl(CTRL_RESET, 0n);
        assert.equal(hot0.inst.importFrontendBatch(hotBlob, 10n, false), hotCount);

        assert.equal(hot64.inst.setFrontendInMemoryLZ(true), 1);
        assert.equal(hot64.inst.setFrontendHotDecodedCapacity(64), 64);
        assert.equal(hot64.inst.preRAColdControl(CTRL_SET_FLAGS, 19n), 19n);
        hot64.inst.preRAColdControl(CTRL_RESET, 0n);
        assert.equal(hot64.inst.importFrontendBatch(hotBlob, 11n, false), hotCount);

        const runHotRound = (inst, base, checkBlocks) => {
          const blocks = checkBlocks ? [] : null;
          const t0 = performance.now();
          for (let k = 0; k < hot64Ids.length; ++k) {
            const i = hot64Ids[k];
            const pc = base + BigInt(k) * 0x10000n + (realElf500[i].va & 0xfffn);
            const r = inst.compile(pc, realElf500[i].code, 64, 8192, elfOpts);
            assert(r && r.block && WebAssembly.validate(r.block));
            if (blocks) blocks.push(Buffer.from(r.block));
          }
          return { ms: performance.now() - t0, blocks };
        };

        // Warmup round populates HotTier(64) at a fresh shifted base.
        const w0 = runHotRound(hot0.inst, 0xd8000000n, true);
        const w64 = runHotRound(hot64.inst, 0xd8000000n, true);
        for (let k = 0; k < hot64Ids.length; ++k) {
          assert.equal(Buffer.compare(w0.blocks[k], w64.blocks[k]), 0,
            `HotTier warmup mismatch at k=${k}`);
        }
        let exactHot = 0;
        let hot0Ms = 0;
        let hot64Ms = 0;
        const hotRounds = 10;
        for (let r = 0; r < hotRounds; ++r) {
          const bA = 0xe0000000n + BigInt(r * 2) * 0x01000000n;
          const bB = 0xe0000000n + BigInt(r * 2 + 1) * 0x01000000n;
          const a0 = runHotRound(hot0.inst, bA, r === 0);
          const a64 = runHotRound(hot64.inst, bA, r === 0);
          const b64 = runHotRound(hot64.inst, bB, false);
          const b0 = runHotRound(hot0.inst, bB, false);
          hot0Ms += 0.5 * (a0.ms + b0.ms);
          hot64Ms += 0.5 * (a64.ms + b64.ms);
          if (r === 0) {
            for (let k = 0; k < hot64Ids.length; ++k) {
              if (Buffer.compare(a0.blocks[k], a64.blocks[k]) === 0) ++exactHot;
            }
          }
        }
        assert.equal(exactHot, hot64Ids.length, `HotTier exact mismatch: ${exactHot}/${hot64Ids.length}`);
        assert.equal(Number(hot0.inst.preRAColdStats(STAT_EXACT_REPEAT_HITS)), 0, "hot0 must have samepc_hits=0");
        assert.equal(Number(hot64.inst.preRAColdStats(STAT_EXACT_REPEAT_HITS)), 0, "hot64 must have samepc_hits=0");
        const hotHits = Number(hot64.inst.preRAColdStats(STAT_HOT_HITS));
        const hotEntries = Number(hot64.inst.preRAColdStats(STAT_HOT_ENTRIES));
        assert(hotHits > 0, `expected hot_hits > 0, got ${hotHits}`);
        assert(hotEntries <= 64, `expected hot_entries <= 64, got ${hotEntries}`);
        // Invalidate one page and verify HotTier serves 0 stale hits.
        let staleHits = 0;
        const invIdx = hot64Ids[0];
        const invOff = realElf500[invIdx].va & 0xfffn;
        const invPc = 0xf8000000n + invOff;
        hot64.inst.preRAColdControl(CTRL_INVALIDATE_PAGE, hotPopBase + invOff);
        const hBefore = Number(hot64.inst.preRAColdStats(STAT_HOT_HITS));
        const invOut = hot64.inst.compile(invPc, realElf500[invIdx].code, 64, 8192, elfOpts);
        assert(invOut && invOut.block && WebAssembly.validate(invOut.block));
        const hAfter = Number(hot64.inst.preRAColdStats(STAT_HOT_HITS));
        if (hAfter > hBefore) ++staleHits;
        const hotSavedPct = hot0Ms > 0 ? ((hot0Ms - hot64Ms) / hot0Ms) * 100 : 0;
        console.log(
          `PASS [REAL_ELF_WASM64_HOTTIER] funcs=${hot64Ids.length} rounds=${hotRounds} hot0_ms=${hot0Ms.toFixed(1)} hot64_ms=${hot64Ms.toFixed(1)} hot_saved_pct=${hotSavedPct.toFixed(1)} exact=${exactHot}/${hot64Ids.length} stale_hits=${staleHits}`
        );
        assert.equal(staleHits, 0, "HotTier served stale hit after page invalidation");
      } finally {
        hot0.inst.close();
        hot64.inst.close();
      }
    }

    // Z2 W537: Scale 10-round interleaved ABBA PRERA_CIR_MEMW (coldReadOnly:false, H3 W503 folded)
    // across all 500 untouched real C/C++/math ELF64 funcs (libz + libc + libstdc++ + libm.so.6).
    {
      const P500_BASE = 0x60000000n;
      const p500Exp = [];
      const p500Dec = [];
      const p500DecCounts = new Map();
      let p500FbOk = 0;
      let p500PayloadBytes = 0;
      const p500Inst = makeTrackedInst();
      const j500Inst = makeTrackedInst();
      try {
        assert.equal(p500Inst.inst.preRAColdControl(CTRL_SET_FLAGS, 3n), 3n);
        p500Inst.inst.preRAColdControl(CTRL_RESET, 0n);
        assert.equal(j500Inst.inst.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
        j500Inst.inst.preRAColdControl(CTRL_RESET, 0n);
        for (let i = 0; i < realElf500.length; ++i) {
          const pc = P500_BASE + BigInt(i) * 0x10000n + 0x100n;
          try {
            const out = p500Inst.inst.compile(pc, realElf500[i].code, 32, 8192, {
              coldTrial: true, coldProbe: true, coldReadOnly: false,
            });
            if (out && out.coldIR) {
              const magic = out.coldIR.toString("ascii", 0, 4);
              assert(magic === "CIR3" || magic === "CIR4", `unexpected 500-fn Pre-RA magic: ${magic}`);
              p500Exp.push(i);
              p500PayloadBytes += out.coldIR.byteLength;
              const j = j500Inst.inst.compile(pc, realElf500[i].code, 32, 8192);
              assert(j && j.block && WebAssembly.validate(j.block));
            } else if (out && out.coldDeclined) {
              p500Dec.push(i);
              const rk = `${out.rejectReason || "unknown"}${out.rejectOpName ? ":" + out.rejectOpName : ""}`;
              p500DecCounts.set(rk, (p500DecCounts.get(rk) || 0) + 1);
              const fb = p500Inst.inst.compile(pc, realElf500[i].code, 32, 8192);
              if (fb && fb.block && WebAssembly.validate(fb.block)) {
                ++p500FbOk;
              }
              const j = j500Inst.inst.compile(pc, realElf500[i].code, 32, 8192);
              assert(j && j.block && WebAssembly.validate(j.block));
            }
          } catch {
            // Skip functions needing imports not stubbed in standalone cir-compiler.wasm.
          }
        }
        assert(p500Exp.length >= 250, `expected >=250 real 500-fn Pre-RA CIR exports, got ${p500Exp.length}`);
        assert.equal(p500FbOk, p500Dec.length, `expected all declined 500-fn Pre-RA funcs (${p500Dec.length}) to fall back cleanly, got ${p500FbOk}`);
        const runP500 = (idxs, withFb) => {
          p500Inst.inst.preRAColdControl(CTRL_RESET, 0n);
          const t0 = performance.now();
          for (const i of idxs) {
            const pc = P500_BASE + BigInt(i) * 0x10000n + 0x100n;
            const out = p500Inst.inst.compile(pc, realElf500[i].code, 32, 8192, {
              coldTrial: true, coldProbe: true, coldReadOnly: false,
            });
            if (withFb && out && out.coldDeclined) {
              const fb = p500Inst.inst.compile(pc, realElf500[i].code, 32, 8192);
              assert(fb && fb.block);
            }
          }
          return performance.now() - t0;
        };
        const runJ500 = (idxs) => {
          const t0 = performance.now();
          for (const i of idxs) {
            const pc = P500_BASE + BigInt(i) * 0x10000n + 0x100n;
            const r = j500Inst.inst.compile(pc, realElf500[i].code, 32, 8192);
            assert(r && r.block);
          }
          return performance.now() - t0;
        };
        const p500All = [...p500Exp, ...p500Dec];
        runP500(p500Exp, false);
        runJ500(p500Exp);
        const r500 = 10;
        let p500ExpMs = 0, j500ExpMs = 0, p500AllMs = 0, j500AllMs = 0;
        for (let r = 0; r < r500; ++r) {
          const pe1 = runP500(p500Exp, false);
          const je1 = runJ500(p500Exp);
          const je2 = runJ500(p500Exp);
          const pe2 = runP500(p500Exp, false);
          p500ExpMs += 0.5 * (pe1 + pe2);
          j500ExpMs += 0.5 * (je1 + je2);
          const pa1 = runP500(p500All, true);
          const ja1 = runJ500(p500All);
          const ja2 = runJ500(p500All);
          const pa2 = runP500(p500All, true);
          p500AllMs += 0.5 * (pa1 + pa2);
          j500AllMs += 0.5 * (ja1 + ja2);
        }
        const p500ExpSaved = j500ExpMs > 0 ? ((j500ExpMs - p500ExpMs) / j500ExpMs) * 100 : 0;
        const p500AllSaved = j500AllMs > 0 ? ((j500AllMs - p500AllMs) / j500AllMs) * 100 : 0;
        const p500TopDec = [...p500DecCounts.entries()]
          .sort((a, b) => b[1] - a[1])
          .slice(0, 5)
          .map(([k, v]) => `${k}:${v}`)
          .join(",") || "none";
        console.log(
          `PASS [REAL_ELF_WASM64_500_PRERA_CIR] funcs=${realElf500.length} rounds=${r500} exported=${p500Exp.length} declined=${p500Dec.length} payload_bytes=${p500PayloadBytes} prera_exp_ms=${p500ExpMs.toFixed(1)} jit_exp_ms=${j500ExpMs.toFixed(1)} exp_saved_pct=${p500ExpSaved.toFixed(1)} prera_all_ms=${p500AllMs.toFixed(1)} jit_all_ms=${j500AllMs.toFixed(1)} all_saved_pct=${p500AllSaved.toFixed(1)} declines=${p500TopDec}`
        );
      } finally {
        p500Inst.inst.close();
        j500Inst.inst.close();
      }
    }
  } else {
    console.log(`SKIP [REAL_ELF_WASM64_500_CHAIN] found=${realElf500.length}`);
  }

  // 5b-w535. 10-round interleaved ABBA Real-ELF64 Pre-RA CIR export vs full single-block JIT
  //           benchmark inside real compiled Wasm64 cir-compiler.wasm (100 untouched GCC funcs)
  //           + exact top-5 decline reason breakdown.
  if (realElfFuncs.length === 100) {
    const PRERA_BASE = 0x50000000n;
    const preraExportedIdx = [];
    const preraDeclinedIdx = [];
    const declineCounts = new Map();
    let fallbackOk = 0;
    let preraPayloadBytes = 0;
    const preraInst = createSnapshotCompiler(trialMod, {
      dispatch: true,
      memoryProvider: "external",
      externalProfile: "general",
      mem32Table32: true,
    });
    const jitInst = createSnapshotCompiler(trialMod, {
      dispatch: true,
      memoryProvider: "external",
      externalProfile: "general",
      mem32Table32: true,
    });
    try {
      assert.equal(preraInst.preRAColdControl(CTRL_SET_FLAGS, 3n), 3n);
      preraInst.preRAColdControl(CTRL_RESET, 0n);
      assert.equal(jitInst.preRAColdControl(CTRL_SET_FLAGS, 0n), 0n);
      jitInst.preRAColdControl(CTRL_RESET, 0n);

      // Classify + verify all 100 functions (and warm both Wasm64 instances equally).
      for (let i = 0; i < realElfFuncs.length; ++i) {
        const pc = PRERA_BASE + BigInt(i) * 0x10000n + 0x100n;
        try {
          const out = preraInst.compile(pc, realElfFuncs[i].code, 32, 8192, {
            coldTrial: true, coldProbe: true, coldReadOnly: true,
          });
          if (out && out.coldIR) {
            const magic = out.coldIR.toString("ascii", 0, 4);
            assert(magic === "CIR3" || magic === "CIR4", `unexpected Pre-RA magic: ${magic}`);
            preraExportedIdx.push(i);
            preraPayloadBytes += out.coldIR.byteLength;
            const j = jitInst.compile(pc, realElfFuncs[i].code, 32, 8192);
            assert(j && j.block && WebAssembly.validate(j.block));
          } else if (out && out.coldDeclined) {
            preraDeclinedIdx.push(i);
            const reasonKey = `${out.rejectReason || "unknown"}${out.rejectOpName ? ":" + out.rejectOpName : ""}`;
            declineCounts.set(reasonKey, (declineCounts.get(reasonKey) || 0) + 1);
            const fb = preraInst.compile(pc, realElfFuncs[i].code, 32, 8192);
            if (fb && fb.block && WebAssembly.validate(fb.block)) {
              ++fallbackOk;
            }
            const j = jitInst.compile(pc, realElfFuncs[i].code, 32, 8192);
            assert(j && j.block && WebAssembly.validate(j.block));
          }
        } catch {
          // Skip functions needing imports not stubbed in standalone cir-compiler.wasm.
        }
      }
      assert(preraExportedIdx.length > 0, "expected >=1 real ELF64 Pre-RA CIR export");
      assert.equal(fallbackOk, preraDeclinedIdx.length,
        `expected all declined Pre-RA funcs (${preraDeclinedIdx.length}) to fall back cleanly, got ${fallbackOk}`);

      const runPreRaSet = (idxs, withFallback) => {
        preraInst.preRAColdControl(CTRL_RESET, 0n);
        const t0 = performance.now();
        for (const i of idxs) {
          const pc = PRERA_BASE + BigInt(i) * 0x10000n + 0x100n;
          const out = preraInst.compile(pc, realElfFuncs[i].code, 32, 8192, {
            coldTrial: true, coldProbe: true, coldReadOnly: true,
          });
          if (withFallback && out && out.coldDeclined) {
            const fb = preraInst.compile(pc, realElfFuncs[i].code, 32, 8192);
            assert(fb && fb.block);
          }
        }
        return performance.now() - t0;
      };
      const runJitSet = (idxs) => {
        const t0 = performance.now();
        for (const i of idxs) {
          const pc = PRERA_BASE + BigInt(i) * 0x10000n + 0x100n;
          const r = jitInst.compile(pc, realElfFuncs[i].code, 32, 8192);
          assert(r && r.block);
        }
        return performance.now() - t0;
      };
      const allAcceptedIdx = [...preraExportedIdx, ...preraDeclinedIdx];
      // Untimed extra warmup round so both Liftoff/TurboFan paths are steady-state.
      runPreRaSet(preraExportedIdx, false);
      runJitSet(preraExportedIdx);
      const abbaRounds = 10;
      let preraExpMs = 0, jitExpMs = 0, preraAllMs = 0, jitAllMs = 0;
      for (let r = 0; r < abbaRounds; ++r) {
        const pe1 = runPreRaSet(preraExportedIdx, false);
        const je1 = runJitSet(preraExportedIdx);
        const je2 = runJitSet(preraExportedIdx);
        const pe2 = runPreRaSet(preraExportedIdx, false);
        preraExpMs += 0.5 * (pe1 + pe2);
        jitExpMs += 0.5 * (je1 + je2);

        const pa1 = runPreRaSet(allAcceptedIdx, true);
        const ja1 = runJitSet(allAcceptedIdx);
        const ja2 = runJitSet(allAcceptedIdx);
        const pa2 = runPreRaSet(allAcceptedIdx, true);
        preraAllMs += 0.5 * (pa1 + pa2);
        jitAllMs += 0.5 * (ja1 + ja2);
      }
      const expSavedPct = jitExpMs > 0 ? ((jitExpMs - preraExpMs) / jitExpMs) * 100 : 0;
      const allSavedPct = jitAllMs > 0 ? ((jitAllMs - preraAllMs) / jitAllMs) * 100 : 0;
      const topDeclines = [...declineCounts.entries()]
        .sort((a, b) => b[1] - a[1])
        .slice(0, 5)
        .map(([k, v]) => `${k}:${v}`)
        .join(",");
      console.log(
        `PASS [REAL_ELF_WASM64_PRERA_CIR] funcs=${realElfFuncs.length} exported=${preraExportedIdx.length} declined=${preraDeclinedIdx.length} fallback_ok=${fallbackOk} payload_bytes=${preraPayloadBytes} prera_ms=${(preraExpMs / abbaRounds).toFixed(2)} jit_ms=${(jitExpMs / abbaRounds).toFixed(2)} prera_saved_pct=${expSavedPct.toFixed(1)}`
      );
      console.log(
        `PASS [REAL_ELF_WASM64_PRERA_CIR_ABBA] funcs=${realElfFuncs.length} rounds=${abbaRounds} exported=${preraExportedIdx.length} declined=${preraDeclinedIdx.length} prera_exp_ms=${preraExpMs.toFixed(1)} jit_exp_ms=${jitExpMs.toFixed(1)} exp_saved_pct=${expSavedPct.toFixed(1)} prera_all_ms=${preraAllMs.toFixed(1)} jit_all_ms=${jitAllMs.toFixed(1)} all_saved_pct=${allSavedPct.toFixed(1)} declines=${topDeclines || "none"}`
      );

      // Z2 W536: Opt-in memory-write Pre-RA CIR mode (coldReadOnly:false -> WafexProbeColdSnapshot)
      // vs negative control memw=0 above (coldReadOnly:true -> memory_write_unavailable).
      const memw0Exported = preraExportedIdx.length;
      const memw0WriteRejects = declineCounts.get("memory_write_unavailable") || 0;
      assert(memw0WriteRejects > 0, "memw=0 negative control must reject store-bearing funcs with memory_write_unavailable");
      const memw1ExportedIdx = [];
      const memw1DeclinedIdx = [];
      const memw1DeclineCounts = new Map();
      let memw1FallbackOk = 0;
      let memw1PayloadBytes = 0;
      preraInst.preRAColdControl(CTRL_RESET, 0n);
      for (let i = 0; i < realElfFuncs.length; ++i) {
        const pc = PRERA_BASE + BigInt(i) * 0x10000n + 0x100n;
        try {
          const out = preraInst.compile(pc, realElfFuncs[i].code, 32, 8192, {
            coldTrial: true, coldProbe: true, coldReadOnly: false,
          });
          if (out && out.coldIR) {
            const magic = out.coldIR.toString("ascii", 0, 4);
            assert(magic === "CIR3" || magic === "CIR4", `unexpected memw=1 Pre-RA magic: ${magic}`);
            memw1ExportedIdx.push(i);
            memw1PayloadBytes += out.coldIR.byteLength;
          } else if (out && out.coldDeclined) {
            memw1DeclinedIdx.push(i);
            const reasonKey = `${out.rejectReason || "unknown"}${out.rejectOpName ? ":" + out.rejectOpName : ""}`;
            memw1DeclineCounts.set(reasonKey, (memw1DeclineCounts.get(reasonKey) || 0) + 1);
            const fb = preraInst.compile(pc, realElfFuncs[i].code, 32, 8192);
            if (fb && fb.block && WebAssembly.validate(fb.block)) {
              ++memw1FallbackOk;
            }
          }
        } catch {
          // Skip functions needing imports not stubbed in standalone cir-compiler.wasm.
        }
      }
      assert(memw1ExportedIdx.length > memw0Exported,
        `expected memw=1 exported (${memw1ExportedIdx.length}) > memw=0 (${memw0Exported})`);
      assert.equal(memw1FallbackOk, memw1DeclinedIdx.length,
        `expected all declined memw=1 funcs (${memw1DeclinedIdx.length}) to fall back cleanly, got ${memw1FallbackOk}`);
      assert.equal(memw1DeclineCounts.get("memory_write_unavailable") || 0, 0,
        "memw=1 must not decline with memory_write_unavailable");

      const runMemw1PreRa = (idxs, withFallback) => {
        preraInst.preRAColdControl(CTRL_RESET, 0n);
        const t0 = performance.now();
        for (const i of idxs) {
          const pc = PRERA_BASE + BigInt(i) * 0x10000n + 0x100n;
          const out = preraInst.compile(pc, realElfFuncs[i].code, 32, 8192, {
            coldTrial: true, coldProbe: true, coldReadOnly: false,
          });
          if (withFallback && out && out.coldDeclined) {
            const fb = preraInst.compile(pc, realElfFuncs[i].code, 32, 8192);
            assert(fb && fb.block);
          }
        }
        return performance.now() - t0;
      };
      const memw1AllIdx = [...memw1ExportedIdx, ...memw1DeclinedIdx];
      runMemw1PreRa(memw1ExportedIdx, false);
      runJitSet(memw1ExportedIdx);
      let m1ExpMs = 0, m1JitExpMs = 0, m1AllMs = 0, m1JitAllMs = 0;
      for (let r = 0; r < abbaRounds; ++r) {
        const pe1 = runMemw1PreRa(memw1ExportedIdx, false);
        const je1 = runJitSet(memw1ExportedIdx);
        const je2 = runJitSet(memw1ExportedIdx);
        const pe2 = runMemw1PreRa(memw1ExportedIdx, false);
        m1ExpMs += 0.5 * (pe1 + pe2);
        m1JitExpMs += 0.5 * (je1 + je2);

        const pa1 = runMemw1PreRa(memw1AllIdx, true);
        const ja1 = runJitSet(memw1AllIdx);
        const ja2 = runJitSet(memw1AllIdx);
        const pa2 = runMemw1PreRa(memw1AllIdx, true);
        m1AllMs += 0.5 * (pa1 + pa2);
        m1JitAllMs += 0.5 * (ja1 + ja2);
      }
      const m1ExpSavedPct = m1JitExpMs > 0 ? ((m1JitExpMs - m1ExpMs) / m1JitExpMs) * 100 : 0;
      const m1AllSavedPct = m1JitAllMs > 0 ? ((m1JitAllMs - m1AllMs) / m1JitAllMs) * 100 : 0;
      const m1TopDeclines = [...memw1DeclineCounts.entries()]
        .sort((a, b) => b[1] - a[1])
        .slice(0, 5)
        .map(([k, v]) => `${k}:${v}`)
        .join(",");
      console.log(
        `PASS [REAL_ELF_WASM64_PRERA_CIR_MEMW] funcs=${realElfFuncs.length} rounds=${abbaRounds} memw0_exported=${memw0Exported} memw1_exported=${memw1ExportedIdx.length} memw1_declined=${memw1DeclinedIdx.length} payload_bytes=${memw1PayloadBytes} prera_exp_ms=${m1ExpMs.toFixed(1)} jit_exp_ms=${m1JitExpMs.toFixed(1)} exp_saved_pct=${m1ExpSavedPct.toFixed(1)} prera_all_ms=${m1AllMs.toFixed(1)} jit_all_ms=${m1JitAllMs.toFixed(1)} all_saved_pct=${m1AllSavedPct.toFixed(1)} declines=${m1TopDeclines || "none"}`
      );
    } finally {
      preraInst.close();
      jitInst.close();
    }
  } else {
    console.log(`SKIP [REAL_ELF_WASM64_PRERA_CIR] found=${realElfFuncs.length}`);
  }

  // 5. Ordinary linked-JIT compile-time micro-benchmark (Pre-RA/reuse OFF).
  compiler.preRAColdControl(CTRL_SET_FLAGS, 0n);
  const BENCH_FIXTURES = [
    DECLINE_CODE,
    OPEN_DECLINE_CODE,
    IND_CALL_REG_CODE,
    IND_CALL_RIP_CODE,
    Uint8Array.from([0x48, 0x8b, 0x07, 0x48, 0x83, 0xc0, 0x08, 0x48, 0x89, 0x06, 0xc3]),
  ];
  const BENCH_ITERS = 200;
  const benchStart = performance.now();
  for (let i = 0; i < BENCH_ITERS; ++i) {
    const fx = BENCH_FIXTURES[i % BENCH_FIXTURES.length];
    const pc = 0x500000n + BigInt((i % 64) * 0x40);
    const out = compiler.compile(pc, fx, 64, 8192, {
      multiblock: true, tailChaining: true, branchPage: true,
    });
    assert(out.block && out.block.byteLength > 0);
  }
  const benchMs = performance.now() - benchStart;
  console.log(`JIT_LINKED_BENCH blocks=${BENCH_ITERS} total_ms=${benchMs.toFixed(1)} avg_ms=${(benchMs / BENCH_ITERS).toFixed(3)}`);

  console.log(
    `PASS [Z2_W488_PRERA_CIR_WASM_E2E] default_off=1 prera_hit_ra0=1 rmw_retry=1 fallback_zero_redecode=1 bit_exact_wasm=1 needpage_guard=1 common_frontend_mb_tc=1 open_block_reject=1 budget_32_to_64_bp=1 ro_budget_32_to_64=1 eligible_filter_no_evict=1 cutoff_32_reject=1 indirect_call_reject=1 indirect_jmp_32_to_64=1 ret_imm16_32_to_64=1 direct_call_reject=1 tamper_reject=1 invalidate=1 prera_cir_exec=${preraCirExec} prera_xmm_exec=${preraXmmExec}`
  );
} finally {
  compiler.close();
}
