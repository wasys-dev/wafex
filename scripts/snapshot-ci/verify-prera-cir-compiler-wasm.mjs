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

import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { createSnapshotCompiler } from "../../runtime/snapshot-compiler.mjs";

const [normalPath, trialPath] = process.argv.slice(2);
if (!normalPath || !trialPath) {
  console.error("usage: verify-prera-cir-compiler-wasm.mjs <compiler.wasm> <cir-compiler.wasm>");
  process.exit(2);
}

const load = (p) => new WebAssembly.Module(readFileSync(p));
const normalMod = load(normalPath);
const trialMod = load(trialPath);

// Default compiler.wasm export table MUST remain 100% untouched.
const normalExports = new Set(WebAssembly.Module.exports(normalMod).map((e) => e.name));
assert(!normalExports.has("WafexPreRAColdControl"), "default compiler.wasm must not export WafexPreRAColdControl");
assert(!normalExports.has("WafexPreRAColdStats"), "default compiler.wasm must not export WafexPreRAColdStats");

const trialExports = new Set(WebAssembly.Module.exports(trialMod).map((e) => e.name));
assert(trialExports.has("WafexPreRAColdControl"), "cir-compiler.wasm missing WafexPreRAColdControl");
assert(trialExports.has("WafexPreRAColdStats"), "cir-compiler.wasm missing WafexPreRAColdStats");

// Locked WafexPreRAColdControl(op, val) contract (#6133):
const CTRL_QUERY = 0;
const CTRL_SET_FLAGS = 1;
const CTRL_RESET = 2;
const CTRL_INVALIDATE_PAGE = 3;

// Locked WafexPreRAColdStats(slot) contract (#6133, 0..7):
const STAT_PRERA_HITS = 0;
const STAT_PRERA_DECLINES = 1;
const STAT_TOTAL_RA_RUNS = 2;
const STAT_TOTAL_DECODES = 3;
const STAT_REUSE_STORES = 4;
const STAT_REUSE_HITS = 5;
const STAT_REUSE_REJECTS = 6;
const STAT_REUSE_INVALIDATIONS = 7;

// Verified real x86-64 guest sequences:
//   HIT:     mov %rdi, %rax; mov %rsi, %rcx; jmp +0x20 (v1 Pre-RA CIR3 hit, no flags)
//   DECLINE: mov %rdi, %rax; add %rsi, %rax; rdtsc; ret (declines both Pre-RA & Post-RA)
const HIT_CODE = Uint8Array.from([
  0x48, 0x89, 0xf8,
  0x48, 0x89, 0xf1,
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
  const baseDecline = compiler.compile(0x403000n, DECLINE_CODE, 8, 8192);
  assert(baseDecline.block && !baseDecline.coldIR && WebAssembly.validate(baseDecline.block));

  // 2. Opt-in Pre-RA Hit (RA == 0, frontend decode == 1, valid CIR3).
  assert.equal(compiler.preRAColdControl(CTRL_SET_FLAGS, 3n), 3n);
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const hit = compiler.compile(0x402000n, HIT_CODE, 8, 8192, { coldTrial: true, coldProbe: true });
  assert(hit.coldIR && !hit.block, "Pre-RA CIR3 hit must return coldIR");
  assert.equal(hit.coldIR.toString("ascii", 0, 4), "CIR3", "Pre-RA payload must have CIR3 magic");
  assert.equal(stat(STAT_PRERA_HITS), 1, "expected PreRAExportHits == 1");
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 0, "expected TotalRARuns == 0 on Pre-RA hit");
  assert.equal(stat(STAT_TOTAL_DECODES), 1, "expected TotalFrontendDecodes == 1");

  // 3. Opt-in Pre-RA Decline -> exact matching single-block JIT fallback reuse
  //    (ZERO second decode + bit-for-bit identical Wasm vs baseline!).
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const dec = compiler.compile(0x403000n, DECLINE_CODE, 8, 8192, { coldTrial: true, coldProbe: true });
  assert.equal(dec.coldDeclined, true, "expected coldDeclined == true");
  assert.equal(stat(STAT_PRERA_DECLINES), 1, "expected PreRAExportDeclines == 1");
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 1, "expected TotalRARuns == 1 on decline");
  assert.equal(stat(STAT_TOTAL_DECODES), 1, "expected TotalFrontendDecodes == 1 after decline");
  assert.equal(stat(STAT_REUSE_STORES), 1, "expected ReuseProducerStores == 1 after decline");

  const reused = compiler.compile(0x403000n, DECLINE_CODE, 8, 8192);
  assert(reused.block && !reused.coldIR && WebAssembly.validate(reused.block), "fallback must emit valid Wasm");
  assert.equal(Buffer.compare(reused.block, baseDecline.block), 0, "reused Wasm must be bit-for-bit identical to baseline");
  assert.equal(stat(STAT_REUSE_HITS), 1, "expected ReuseConsumerHits == 1");
  assert.equal(stat(STAT_TOTAL_DECODES), 1, "expected TotalFrontendDecodes == 1 (ZERO second decode)");
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 1, "expected TotalRARuns == 1 (ZERO second RA)");

  // 3b. Single-call WafexTryColdSnapshot parity on DECLINE_CODE.
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const tryDec = compiler.compile(0x403000n, DECLINE_CODE, 8, 8192, { coldTrial: true });
  assert(tryDec.block && !tryDec.coldIR && WebAssembly.validate(tryDec.block));
  assert.equal(Buffer.compare(tryDec.block, baseDecline.block), 0, "try-cold fallback Wasm must match baseline");
  assert.equal(stat(STAT_TOTAL_DECODES), 1, "single-call try-cold decline must decode once");
  assert.equal(stat(STAT_TOTAL_RA_RUNS), 1, "single-call try-cold decline must run RA once");

  // 3c. Page-tail NeedPage (status 4) MUST win over Pre-RA short-circuit.
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const np = compiler.compile(0x10000ffen, PAGE_TAIL_CODE, 1, 8192, { coldTrial: true, coldProbe: true });
  assert.deepEqual(np, { needPage: 0x10001000n }, "page-tail partial insn must return NeedPage");
  assert.equal(stat(STAT_PRERA_HITS), 0, "Pre-RA must never short-circuit NeedPage");

  // 4a. Same-instance anti-masquerade: declined single-block probe MUST NOT satisfy multiblock: true.
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const mbProbe = compiler.compile(0x404000n, DECLINE_CODE, 8, 8192, { coldTrial: true, coldProbe: true });
  assert.equal(mbProbe.coldDeclined, true);
  const rejBeforeMb = stat(STAT_REUSE_REJECTS);
  const afterMb = compiler.compile(0x404000n, DECLINE_CODE, 8, 8192, { multiblock: true });
  assert(afterMb.block && WebAssembly.validate(afterMb.block));
  assert.equal(stat(STAT_REUSE_HITS), 0, "single-block probe must not hit multiblock request");
  assert(stat(STAT_REUSE_REJECTS) > rejBeforeMb, "expected ReuseConsumerRejects increment on multiblock mismatch");

  // 4b. 1-bit guest byte tamper MUST NOT hit reuse.
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const tamperProbe = compiler.compile(0x405000n, DECLINE_CODE, 8, 8192, { coldTrial: true, coldProbe: true });
  assert.equal(tamperProbe.coldDeclined, true);
  const tampered = DECLINE_CODE.slice();
  tampered[2] ^= 0x01;
  const rejBeforeTamper = stat(STAT_REUSE_REJECTS);
  const afterTamper = compiler.compile(0x405000n, tampered, 8, 8192);
  assert(afterTamper.block && WebAssembly.validate(afterTamper.block));
  assert.equal(stat(STAT_REUSE_HITS), 0, "tampered bytes must not hit reuse");
  assert(stat(STAT_REUSE_REJECTS) > rejBeforeTamper, "expected ReuseConsumerRejects increment on byte tamper");

  // 4c. Explicit invalidation via WafexPreRAColdControl(3, pc) clears cached entry.
  compiler.preRAColdControl(CTRL_RESET, 0n);
  const invProbe = compiler.compile(0x406000n, DECLINE_CODE, 8, 8192, { coldTrial: true, coldProbe: true });
  assert.equal(invProbe.coldDeclined, true);
  const invBefore = stat(STAT_REUSE_INVALIDATIONS);
  compiler.preRAColdControl(CTRL_INVALIDATE_PAGE, 0x406000n);
  assert(stat(STAT_REUSE_INVALIDATIONS) > invBefore, "expected ReuseInvalidations increment");
  const afterInv = compiler.compile(0x406000n, DECLINE_CODE, 8, 8192);
  assert(afterInv.block && WebAssembly.validate(afterInv.block));
  assert.equal(stat(STAT_REUSE_HITS), 0, "invalidated entry must not hit reuse");

  console.log(
    "PASS [Z2_W488_PRERA_CIR_WASM_E2E] default_off=1 prera_hit_ra0=1 fallback_zero_redecode=1 bit_exact_wasm=1 needpage_guard=1 anti_masquerade=1 tamper_reject=1 invalidate=1"
  );
} finally {
  compiler.close();
}
