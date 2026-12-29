// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';

const rootDir = path.resolve(import.meta.dirname, '..');
const binPath = path.join(rootDir, 'build-fex-ir', 'TestGuestIR');
const outDir = '/tmp/wafex-fexir-test';
fs.mkdirSync(outDir, { recursive: true });

const stdout = execFileSync(binPath, [outDir], { encoding: 'utf8' });
process.stdout.write(stdout);

const m = stdout.match(/OFFSETS frame=(\d+) rip=(\d+) gregs=(\d+) xmm=(\d+) extgpr=(\d+) budget=(\d+) flags=(\d+)/);
assert.ok(m, 'TestGuestIR must print OFFSETS');
const OFFSETS = {
  frame: Number(m[1]),
  rip: Number(m[2]),
  gregs: Number(m[3]),
  xmm: Number(m[4]),
  extgpr: Number(m[5]),
  budget: Number(m[6]),
  flags: Number(m[7]),
};

function runWasm(wasmPath, setupFn) {
  const bytes = fs.readFileSync(wasmPath);
  const mod = new WebAssembly.Module(bytes);
  const memory = new WebAssembly.Memory({ initial: 4n, maximum: 4n, shared: true, address: 'i64' });
  const instance = new WebAssembly.Instance(mod, { env: { memory } });
  const dv = new DataView(memory.buffer);
  const statePtr = 0x2000;
  new Uint8Array(memory.buffer, statePtr, OFFSETS.frame).fill(0);
  dv.setBigUint64(statePtr + OFFSETS.rip, 0x10000n, true);
  dv.setUint32(statePtr + OFFSETS.budget, 1000, true);
  if (setupFn) setupFn(dv, statePtr);
  const exitReason = instance.exports.run(BigInt(statePtr));
  return { exitReason, dv, statePtr };
}

const getGpr = (dv, base, idx) =>
  idx < 16
    ? dv.getBigUint64(base + OFFSETS.gregs + idx * 8, true)
    : dv.getBigUint64(base + OFFSETS.extgpr + (idx - 16) * 8, true);

const setGpr = (dv, base, idx, val) => {
  const off = idx < 16 ? base + OFFSETS.gregs + idx * 8 : base + OFFSETS.extgpr + (idx - 16) * 8;
  dv.setBigUint64(off, BigInt(val), true);
};

// 1. ARM64 V8 execution
{
  const { exitReason, dv, statePtr } = runWasm(path.join(outDir, 'fexir_arm64.wasm'), (dv, base) => {
    // SP = 0x38000 (inside 4-page memory64, away from statePtr)
    setGpr(dv, base, 31, 0x38000n);
    // V1.4S = [1, 2, 3, 4], V2.4S = [10, 20, 30, 40]
    for (let i = 0; i < 4; ++i) {
      dv.setUint32(base + OFFSETS.xmm + 1 * 16 + i * 4, i + 1, true);
      dv.setUint32(base + OFFSETS.xmm + 2 * 16 + i * 4, (i + 1) * 10, true);
    }
  });
  assert.equal(exitReason, 1n, 'ARM64 exitReason should be Syscall (1)');
  assert.equal(getGpr(dv, statePtr, 0), 15n, 'ARM64 X0 loop sum');
  assert.equal(getGpr(dv, statePtr, 1), 0n, 'ARM64 X1 loop counter');
  assert.equal(getGpr(dv, statePtr, 2), 115n, 'ARM64 X2 ADDS');
  assert.equal(getGpr(dv, statePtr, 3), 22n, 'ARM64 X3 CSEL');
  assert.equal(getGpr(dv, statePtr, 4), 23n, 'ARM64 X4 ADDS');
  assert.equal(getGpr(dv, statePtr, 5), 22n, 'ARM64 X5 LDR from [SP]');
  assert.equal(getGpr(dv, statePtr, 6), 0x0A00000000000000n, 'ARM64 X6 REV X19');
  assert.equal(getGpr(dv, statePtr, 7), 60n, 'ARM64 X7 CLZ X19');
  assert.equal(getGpr(dv, statePtr, 8), 93n, 'ARM64 X8 syscall nr');
  assert.equal(getGpr(dv, statePtr, 19), 10n, 'ARM64 X19');
  assert.equal(getGpr(dv, statePtr, 20), 12n, 'ARM64 X20');
  assert.equal(getGpr(dv, statePtr, 21), 22n, 'ARM64 X21');
  assert.equal(getGpr(dv, statePtr, 22), 10n, 'ARM64 X22 MRS TPIDR_EL0 forwarded');
  assert.equal(dv.getFloat64(statePtr + OFFSETS.xmm + 3 * 16, true), 20.0, 'ARM64 D3 SCVTF+FADD');
  for (let i = 0; i < 4; ++i) {
    assert.equal(dv.getUint32(baseOffset(statePtr) + i * 4, true), (i + 1) * 11, `ARM64 NEON V0[${i}]`);
  }
  function baseOffset(s) { return s + OFFSETS.xmm + 0 * 16; }
  console.log('[V8 PASS] ARM64 unified FEXCore::IR -> PassManager -> CompileWasm64IR');
}

// 1b. ARM64 recursive BL -> RET with cross-block DeferredExternalReturnFlags
{
  // Case A: base case w0=1 -> b.ls taken -> external ret; NZCV from cmp(1,1) = Z|C (0x60000000)
  const baseRun = runWasm(path.join(outDir, 'fexir_arm64_ext_ret_flags.wasm'), (dv, base) => {
    setGpr(dv, base, 0, 1n);
    setGpr(dv, base, 30, 0xdead0000n);
    setGpr(dv, base, 31, 0x38000n);
  });
  assert.equal(baseRun.dv.getBigUint64(baseRun.statePtr + OFFSETS.rip, true), 0xdead0000n, 'ARM64 ext-ret base RIP');
  assert.equal(getGpr(baseRun.dv, baseRun.statePtr, 0), 1n, 'ARM64 ext-ret base X0');
  assert.equal(baseRun.dv.getUint32(baseRun.statePtr + OFFSETS.flags, true), 0x60000000, 'ARM64 ext-ret base NZCV');

  // Case B: recursive w0=5 -> sum(1..5)=15 -> external ret; NZCV from cmp(5,1) = C (0x20000000)
  const recRun = runWasm(path.join(outDir, 'fexir_arm64_ext_ret_flags.wasm'), (dv, base) => {
    setGpr(dv, base, 0, 5n);
    setGpr(dv, base, 30, 0xdead0000n);
    setGpr(dv, base, 31, 0x38000n);
  });
  assert.equal(recRun.dv.getBigUint64(recRun.statePtr + OFFSETS.rip, true), 0xdead0000n, 'ARM64 ext-ret rec RIP');
  assert.equal(getGpr(recRun.dv, recRun.statePtr, 0), 15n, 'ARM64 ext-ret rec X0');
  assert.equal(recRun.dv.getUint32(recRun.statePtr + OFFSETS.flags, true), 0x20000000, 'ARM64 ext-ret rec NZCV');
  console.log('[V8 PASS] ARM64 DeferredExternalReturnFlags external NZCV + recursion');
}

// 1c. ARM64 CMP + CCMP + B.cc (SubCondSub) fusion
{
  const cases = [
    [0n, 5n, 2n, 0x40000000],
    [5n, 0n, 2n, 0x60000000],
    [0n, 0n, 2n, 0x40000000],
    [3n, 4n, 1n, 0x20000000],
  ];
  for (const [x0, x1, expX2, expNzcv] of cases) {
    const r = runWasm(path.join(outDir, 'fexir_arm64_sub_cond_sub.wasm'), (dv, base) => {
      setGpr(dv, base, 0, x0);
      setGpr(dv, base, 1, x1);
    });
    assert.equal(r.exitReason, 1n, `SubCondSub (${x0},${x1}) exitReason`);
    assert.equal(getGpr(r.dv, r.statePtr, 2), expX2, `SubCondSub (${x0},${x1}) X2`);
    assert.equal(r.dv.getUint32(r.statePtr + OFFSETS.flags, true), expNzcv, `SubCondSub (${x0},${x1}) NZCV`);
  }
  console.log('[V8 PASS] ARM64 SubCondSub (CMP + CCMP + B.cc) fusion');
}

// 1d. ARM64 CMP + CSET + CSET + SUB (SubNZCV -> NZCVSELECT fusion, dead-NZCV and live-NZCV)
{
  const deadCases = [
    [10n, 5n, 1n],
    [5n, 5n, 0n],
    [0xFFFFFFFDn, 2n, 0xFFFFFFFFn],
    [0x7FFFFFFFn, 0x80000000n, 1n],
  ];
  for (const [w2, w0, expW0] of deadCases) {
    const r = runWasm(path.join(outDir, 'fexir_arm64_cmp_cset_dead.wasm'), (dv, base) => {
      setGpr(dv, base, 0, w0);
      setGpr(dv, base, 2, w2);
      setGpr(dv, base, 3, 7n);
    });
    assert.equal(r.exitReason, 1n, `CmpCsetDead (${w2},${w0}) exitReason`);
    assert.equal(getGpr(r.dv, r.statePtr, 0) & 0xFFFFFFFFn, expW0, `CmpCsetDead (${w2},${w0}) W0`);
    assert.equal(r.dv.getUint32(r.statePtr + OFFSETS.flags, true), 0x60000000, 'CmpCsetDead final NZCV = Z|C');
  }

  const liveRun = runWasm(path.join(outDir, 'fexir_arm64_cmp_cset_live.wasm'), (dv, base) => {
    setGpr(dv, base, 0, 0x80000000n);
    setGpr(dv, base, 2, 0x7FFFFFFFn);
  });
  assert.equal(liveRun.exitReason, 1n, 'CmpCsetLive exitReason');
  assert.equal(getGpr(liveRun.dv, liveRun.statePtr, 1), 1n, 'CmpCsetLive W1 = 1');
  // 0x7fffffff - 0x80000000 = 0xffffffff (N=1, Z=0, C=0, V=1 -> 0x90000000)
  assert.equal(liveRun.dv.getUint32(liveRun.statePtr + OFFSETS.flags, true), 0x90000000, 'CmpCsetLive NZCV preserved');
  console.log('[V8 PASS] ARM64 SubNZCV -> NZCVSELECT fusion (dead + live NZCV)');
}

// 1e. ARM64 NEON SMULL / SMULL2 / UMULL (native Wasm SIMD128 extmul)
{
  const r = runWasm(path.join(outDir, 'fexir_arm64_simd_extmul.wasm'), (dv, base) => {
    // v1.4s = [-3, 10, -5, 100], v2.4s = [7, 20, -4, 30]
    const v1 = [-3, 10, -5, 100];
    const v2 = [7, 20, -4, 30];
    for (let i = 0; i < 4; ++i) {
      dv.setInt32(base + OFFSETS.xmm + 1 * 16 + i * 4, v1[i], true);
      dv.setInt32(base + OFFSETS.xmm + 2 * 16 + i * 4, v2[i], true);
    }
  });
  assert.equal(r.exitReason, 1n, 'SimdExtmul exitReason');
  assert.equal(r.dv.getBigInt64(r.statePtr + OFFSETS.xmm + 0 * 16 + 0, true), -21n, 'SMULL lane 0');
  assert.equal(r.dv.getBigInt64(r.statePtr + OFFSETS.xmm + 0 * 16 + 8, true), 200n, 'SMULL lane 1');
  assert.equal(r.dv.getBigInt64(r.statePtr + OFFSETS.xmm + 3 * 16 + 0, true), 20n, 'SMULL2 lane 0');
  assert.equal(r.dv.getBigInt64(r.statePtr + OFFSETS.xmm + 3 * 16 + 8, true), 3000n, 'SMULL2 lane 1');
  assert.equal(r.dv.getBigUint64(r.statePtr + OFFSETS.xmm + 4 * 16 + 0, true), 0xFFFFFFFDn * 7n, 'UMULL lane 0');
  assert.equal(r.dv.getBigUint64(r.statePtr + OFFSETS.xmm + 4 * 16 + 8, true), 200n, 'UMULL lane 1');
  console.log('[V8 PASS] ARM64 NEON SMULL/SMULL2/UMULL native SIMD128 extmul');
}

// 2. ARM32 A32 V8 execution
{
  const { exitReason, dv, statePtr } = runWasm(path.join(outDir, 'fexir_arm32.wasm'));
  assert.equal(exitReason, 1n, 'ARM32 A32 exitReason should be Syscall (1)');
  assert.equal(getGpr(dv, statePtr, 0), 15n, 'ARM32 A32 R0 loop sum');
  assert.equal(getGpr(dv, statePtr, 1), 0n, 'ARM32 A32 R1 loop counter');
  assert.equal(getGpr(dv, statePtr, 2), 28n, 'ARM32 A32 R2 CLZ R0');
  assert.equal(getGpr(dv, statePtr, 3), 420n, 'ARM32 A32 R3 UMULL lo');
  assert.equal(getGpr(dv, statePtr, 4), 0n, 'ARM32 A32 R4 UMULL hi');
  assert.equal(getGpr(dv, statePtr, 7), 1n, 'ARM32 A32 R7 syscall nr');
  console.log('[V8 PASS] ARM32 A32 unified FEXCore::IR -> PassManager -> CompileWasm64IR');
}

// 3. ARM32 Thumb-2 V8 execution
{
  const { exitReason, dv, statePtr } = runWasm(path.join(outDir, 'fexir_thumb2.wasm'));
  assert.equal(exitReason, 1n, 'ARM32 Thumb-2 exitReason should be Syscall (1)');
  assert.equal(getGpr(dv, statePtr, 0), 15n, 'ARM32 Thumb-2 R0 loop sum');
  assert.equal(getGpr(dv, statePtr, 1), 0n, 'ARM32 Thumb-2 R1 loop counter');
  assert.equal(getGpr(dv, statePtr, 7), 1n, 'ARM32 Thumb-2 R7 syscall nr');
  console.log('[V8 PASS] ARM32 Thumb-2 unified FEXCore::IR -> PassManager -> CompileWasm64IR');
}

// 4. RISC-V 64 V8 execution
{
  const { exitReason, dv, statePtr } = runWasm(path.join(outDir, 'fexir_rv64.wasm'));
  assert.equal(exitReason, 1n, 'RV64 exitReason should be Syscall (1)');
  assert.equal(getGpr(dv, statePtr, 10), 15n, 'RV64 x10 loop sum');
  assert.equal(getGpr(dv, statePtr, 11), 0n, 'RV64 x11 loop counter');
  assert.equal(getGpr(dv, statePtr, 12), 25n, 'RV64 x12 = x10 + x21');
  assert.equal(getGpr(dv, statePtr, 17), 93n, 'RV64 x17 syscall nr');
  assert.equal(getGpr(dv, statePtr, 20), 7n, 'RV64 x20');
  assert.equal(getGpr(dv, statePtr, 21), 10n, 'RV64 x21');
  assert.equal(dv.getBigUint64(statePtr + OFFSETS.xmm + 1 * 16, true), 14n, 'RV64 f1 FMV.D.X + FADD.D');
  console.log('[V8 PASS] RISC-V 64 unified FEXCore::IR -> PassManager -> CompileWasm64IR');
}

// 5. RISC-V 32 V8 execution
{
  const { exitReason, dv, statePtr } = runWasm(path.join(outDir, 'fexir_rv32.wasm'));
  assert.equal(exitReason, 1n, 'RV32 exitReason should be Syscall (1)');
  assert.equal(getGpr(dv, statePtr, 10), 15n, 'RV32 x10 loop sum');
  assert.equal(getGpr(dv, statePtr, 11), 0n, 'RV32 x11 loop counter');
  assert.equal(getGpr(dv, statePtr, 12), 25n, 'RV32 x12 = x10 + x21');
  assert.equal(getGpr(dv, statePtr, 17), 93n, 'RV32 x17 syscall nr');
  console.log('[V8 PASS] RISC-V 32 unified FEXCore::IR -> PassManager -> CompileWasm64IR');
}

// 6. ARM64 multi-function BatchModuleCodeManager (3 regions in 1 Wasm64 module: b0, b1, b2)
{
  const bytes = fs.readFileSync(path.join(outDir, 'fexir_arm64_batch.wasm'));
  const mod = new WebAssembly.Module(bytes);
  const memory = new WebAssembly.Memory({ initial: 4n, maximum: 4n, shared: true, address: 'i64' });
  const table = new WebAssembly.Table({ initial: 8n, maximum: 16n, element: 'anyfunc', address: 'i64' });
  const instance = new WebAssembly.Instance(mod, {
    env: {
      memory,
      __indirect_function_table: table,
    },
  });
  assert.equal(typeof instance.exports.b0, 'function', 'Batch module exports b0');
  assert.equal(typeof instance.exports.b1, 'function', 'Batch module exports b1');
  assert.equal(typeof instance.exports.b2, 'function', 'Batch module exports b2');

  const dv = new DataView(memory.buffer);
  const statePtr = 0x2000;
  const resetState = (entryPc, setupFn) => {
    new Uint8Array(memory.buffer, statePtr, OFFSETS.frame).fill(0);
    dv.setBigUint64(statePtr + OFFSETS.rip, entryPc, true);
    dv.setUint32(statePtr + OFFSETS.budget, 1000, true);
    if (setupFn) setupFn(dv, statePtr);
  };

  // b0: recursive sum(1..5) = 15
  resetState(0x20000n, (d, base) => {
    setGpr(d, base, 0, 5n);
    setGpr(d, base, 30, 0xdead0000n);
    setGpr(d, base, 31, 0x38000n);
  });
  instance.exports.b0(BigInt(statePtr));
  assert.equal(dv.getBigUint64(statePtr + OFFSETS.rip, true), 0xdead0000n, 'Batch b0 RIP');
  assert.equal(getGpr(dv, statePtr, 0), 15n, 'Batch b0 recursive X0 = 15');
  assert.equal(dv.getUint32(statePtr + OFFSETS.flags, true), 0x20000000, 'Batch b0 external NZCV');

  // b1: loop + CSEL + TPIDR_EL0 + stack + NEON VADD.4S
  resetState(0x10000n, (d, base) => {
    setGpr(d, base, 31, 0x38000n);
    for (let i = 0; i < 4; ++i) {
      d.setUint32(base + OFFSETS.xmm + 1 * 16 + i * 4, i + 1, true);
      d.setUint32(base + OFFSETS.xmm + 2 * 16 + i * 4, (i + 1) * 10, true);
    }
  });
  const exitB1 = instance.exports.b1(BigInt(statePtr));
  assert.equal(exitB1, 1n, 'Batch b1 exitReason = Syscall');
  assert.equal(getGpr(dv, statePtr, 0), 15n, 'Batch b1 X0 = 15');
  assert.equal(getGpr(dv, statePtr, 3), 22n, 'Batch b1 X3 = 22');
  assert.equal(getGpr(dv, statePtr, 22), 10n, 'Batch b1 X22 = 10');
  for (let i = 0; i < 4; ++i) {
    assert.equal(dv.getUint32(statePtr + OFFSETS.xmm + i * 4, true), (i + 1) * 11, `Batch b1 NEON V0[${i}]`);
  }

  // b2: CMP + CCMP + B.cc
  resetState(0x30000n, (d, base) => {
    setGpr(d, base, 0, 5n);
    setGpr(d, base, 1, 0n);
  });
  const exitB2 = instance.exports.b2(BigInt(statePtr));
  assert.equal(exitB2, 1n, 'Batch b2 exitReason = Syscall');
  assert.equal(getGpr(dv, statePtr, 2), 2n, 'Batch b2 X2 = 2');
  console.log('[V8 PASS] ARM64 multi-function BatchModuleCodeManager (3 regions -> 1 Wasm64 module)');
}

// 7. Cross-region static direct calls & checked returns (b0 -> return_call b2 -> return_call b1)
{
  const bytes = fs.readFileSync(path.join(outDir, 'fexir_arm64_direct_call_batch.wasm'));
  const mod = new WebAssembly.Module(bytes);
  const memory = new WebAssembly.Memory({ initial: 4n, maximum: 4n, shared: true, address: 'i64' });
  const table = new WebAssembly.Table({ initial: 8n, maximum: 16n, element: 'anyfunc', address: 'i64' });
  const instance = new WebAssembly.Instance(mod, {
    env: {
      memory,
      __indirect_function_table: table,
    },
  });

  const dv = new DataView(memory.buffer);
  const statePtr = 0x2000;
  const resetState = (entryPc, setupFn) => {
    new Uint8Array(memory.buffer, statePtr, OFFSETS.frame).fill(0);
    dv.setBigUint64(statePtr + OFFSETS.rip, entryPc, true);
    dv.setUint32(statePtr + OFFSETS.budget, 1000, true);
    if (setupFn) setupFn(dv, statePtr);
  };

  // Call b0 ONCE: must tail-call b2, then checked-return to b1, hitting SVC #0!
  resetState(0x10000n);
  const exitB0 = instance.exports.b0(BigInt(statePtr));
  assert.equal(exitB0, 1n, 'DirectCallBatch b0->b2->b1 exitReason = Syscall (1)');
  assert.equal(getGpr(dv, statePtr, 0), 35n, 'DirectCallBatch X0 = (10+20)+5 = 35');
  assert.equal(getGpr(dv, statePtr, 8), 93n, 'DirectCallBatch X8 = 93');
  assert.equal(getGpr(dv, statePtr, 30), 0x1000Cn, 'DirectCallBatch X30 = 0x1000C');

  // Call b2 directly with unknown X30=0xdead0000: checked return must miss & fall back to Continue (0)
  resetState(0x20000n, (d, base) => {
    setGpr(d, base, 0, 7n);
    setGpr(d, base, 1, 8n);
    setGpr(d, base, 30, 0xdead0000n);
  });
  const exitFallback = instance.exports.b2(BigInt(statePtr));
  assert.equal(exitFallback, 0n, 'DirectCallBatch unknown RET exitReason = Continue (0)');
  assert.equal(getGpr(dv, statePtr, 0), 15n, 'DirectCallBatch X0 = 7+8 = 15');
  assert.equal(dv.getBigUint64(statePtr + OFFSETS.rip, true), 0xdead0000n, 'DirectCallBatch fallback RIP = 0xdead0000');
  console.log('[V8 PASS] ARM64 cross-region direct return_call + checked return (b0 -> b2 -> b1)');
}

// 8. ARM64 NativeFloatMath vector & scalar int<->float conversions
{
  const r = runWasm(path.join(outDir, 'fexir_arm64_float_cvt.wasm'), (dv, base) => {
    const v1 = [-7, 0, 42, 12345];
    const v4 = [-3.7, -0.5, 2.6, 3.5];
    for (let i = 0; i < 4; ++i) {
      dv.setInt32(base + OFFSETS.xmm + 1 * 16 + i * 4, v1[i], true);
      dv.setFloat32(base + OFFSETS.xmm + 4 * 16 + i * 4, v4[i], true);
    }
    dv.setFloat64(base + OFFSETS.xmm + 3 * 16, 3.6, true);
  });
  assert.equal(r.exitReason, 1n, 'FloatCvt exitReason');
  assert.equal(r.dv.getFloat32(r.statePtr + OFFSETS.xmm + 0 * 16 + 0, true), -7.0, 'SCVTF lane 0');
  assert.equal(r.dv.getFloat32(r.statePtr + OFFSETS.xmm + 0 * 16 + 12, true), 12345.0, 'SCVTF lane 3');
  const expZ = [-3, 0, 2, 3];
  const expN = [-4, 0, 3, 4];
  for (let i = 0; i < 4; ++i) {
    assert.equal(r.dv.getInt32(r.statePtr + OFFSETS.xmm + 2 * 16 + i * 4, true), expZ[i], `FCVTZS lane ${i}`);
    assert.equal(r.dv.getInt32(r.statePtr + OFFSETS.xmm + 5 * 16 + i * 4, true), expN[i], `FCVTNS lane ${i}`);
  }
  assert.equal(getGpr(r.dv, r.statePtr, 0), 4n, 'FCVTNS W0 = round(3.6) = 4');
  assert.equal(getGpr(r.dv, r.statePtr, 1), 3n, 'FCVTZS W1 = trunc(3.6) = 3');
  console.log('[V8 PASS] ARM64 NativeFloatMath SCVTF.4S / FCVTZS.4S / FCVTNS.4S / scalar FCVTNS');
}

// 9. ARM64 NativeFloatMath vector & scalar FMAX/FMIN/FRINT*
{
  const r = runWasm(path.join(outDir, 'fexir_arm64_float_minmax_round.wasm'), (dv, base) => {
    const v1 = [-5.0, 1.5, 2.0, 10.0];
    const v4 = [-3.75, -0.5, 2.25, 3.5];
    for (let i = 0; i < 4; ++i) {
      dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + i * 4, v1[i], true);
      dv.setFloat32(base + OFFSETS.xmm + 4 * 16 + i * 4, v4[i], true);
    }
    dv.setFloat64(base + OFFSETS.xmm + 2 * 16, -2.5, true);
    dv.setFloat64(base + OFFSETS.xmm + 3 * 16, 3.75, true);
  });
  assert.equal(r.exitReason, 1n, 'FloatMinMaxRound exitReason');
  const expMax = [-3.75, 1.5, 2.25, 10.0];
  const expMin = [-5.0, -0.5, 2.0, 3.5];
  const expCeil = [-3.0, -0.0, 3.0, 4.0];
  const expFloor = [-4.0, -1.0, 2.0, 3.0];
  for (let i = 0; i < 4; ++i) {
    assert.equal(r.dv.getFloat32(r.statePtr + OFFSETS.xmm + 6 * 16 + i * 4, true), expMax[i], `FMAX.4S lane ${i}`);
    assert.equal(r.dv.getFloat32(r.statePtr + OFFSETS.xmm + 7 * 16 + i * 4, true), expMin[i], `FMIN.4S lane ${i}`);
    assert.equal(r.dv.getFloat32(r.statePtr + OFFSETS.xmm + 8 * 16 + i * 4, true), expCeil[i], `FRINTP.4S lane ${i}`);
    assert.equal(r.dv.getFloat32(r.statePtr + OFFSETS.xmm + 9 * 16 + i * 4, true), expFloor[i], `FRINTM.4S lane ${i}`);
  }
  assert.equal(r.dv.getFloat64(r.statePtr + OFFSETS.xmm + 10 * 16, true), 3.75, 'scalar FMAX d10');
  assert.equal(r.dv.getFloat64(r.statePtr + OFFSETS.xmm + 11 * 16, true), -2.5, 'scalar FMIN d11');
  assert.equal(r.dv.getFloat64(r.statePtr + OFFSETS.xmm + 12 * 16, true), 3.0, 'scalar FRINTZ d12');
  console.log('[V8 PASS] ARM64 NativeFloatMath FMAX/FMIN/FRINTP/FRINTM/FRINTZ (vector + scalar)');
}

// 10. RISC-V 64 F/D floating-point (FCVT/FADD/FMADD/FMIN/FMAX/FSGNJN/FLT/FEQ/FCVT.W.D)
{
  const r = runWasm(path.join(outDir, 'fexir_rv64_fp.wasm'), (dv, base) => {
    setGpr(dv, base, 2, 0x7000n);
    setGpr(dv, base, 10, 3n);
    setGpr(dv, base, 11, 5n);
  });
  assert.equal(r.exitReason, 1n, 'RV64 FP exitReason');
  assert.equal(r.dv.getFloat64(r.statePtr + OFFSETS.xmm + 3 * 16, true), 8.0, 'fadd.d f3 = 3+5 = 8');
  assert.equal(r.dv.getFloat64(r.statePtr + OFFSETS.xmm + 4 * 16, true), 23.0, 'fmadd.d f4 = 3*5+8 = 23');
  assert.equal(r.dv.getFloat64(r.statePtr + OFFSETS.xmm + 5 * 16, true), 3.0, 'fmin.d f5 = 3');
  assert.equal(r.dv.getFloat64(r.statePtr + OFFSETS.xmm + 6 * 16, true), 5.0, 'fmax.d f6 = 5');
  assert.equal(r.dv.getFloat64(r.statePtr + OFFSETS.xmm + 7 * 16, true), -23.0, 'fsgnjn.d f7 = -23');
  assert.equal(r.dv.getFloat64(r.statePtr + OFFSETS.xmm + 8 * 16, true), 23.0, 'c.fsdsp + c.fldsp f8 = 23');
  assert.equal(getGpr(r.dv, r.statePtr, 12), 1n, 'flt.d x12 = (3 < 5) = 1');
  assert.equal(getGpr(r.dv, r.statePtr, 13), 1n, 'feq.d x13 = (23 == 23) = 1');
  assert.equal(getGpr(r.dv, r.statePtr, 14), 0xFFFFFFFFFFFFFFE9n, 'fcvt.w.d x14 = sign_ext(-23)');
  console.log('[V8 PASS] RISC-V 64 F/D FCVT/FADD/FMADD/FMIN/FMAX/FSGNJN/FLT/FEQ/FCVT.W.D');
}

// 11. ARM32 VFP floating-point (VMOV S<->R, VCVT.F64.S32, VADD.F64, VMUL.F64, VNEG.F64, VCVT.S32.F64)
{
  const r = runWasm(path.join(outDir, 'fexir_arm32_vfp.wasm'), (dv, base) => {
    setGpr(dv, base, 0, 3n);
    setGpr(dv, base, 1, 4n);
  });
  assert.equal(r.exitReason, 1n, 'ARM32 VFP exitReason');
  assert.equal(r.dv.getFloat64(r.statePtr + OFFSETS.xmm + 4 * 16, true), 7.0, 'vadd.f64 d4 = 3+4 = 7');
  assert.equal(r.dv.getFloat64(r.statePtr + OFFSETS.xmm + 5 * 16, true), 21.0, 'vmul.f64 d5 = 7*3 = 21');
  assert.equal(r.dv.getFloat64(r.statePtr + OFFSETS.xmm + 6 * 16, true), -21.0, 'vneg.f64 d6 = -21');
  assert.equal(getGpr(r.dv, r.statePtr, 2) & 0xFFFFFFFFn, 0xFFFFFFEBn, 'vmov r2, s14 = -21 (u32)');
  console.log('[V8 PASS] ARM32 VFP VMOV/VCVT/VADD.F64/VMUL.F64/VNEG.F64');
}

// 12. ARM64 LSE atomic min/max (LDSMAX/LDSMIN/LDUMAX/LDUMIN)
{
  const r = runWasm(path.join(outDir, 'fexir_arm64_atomic_minmax.wasm'), (dv, base) => {
    setGpr(dv, base, 0, 0x7000n);
    setGpr(dv, base, 1, 3n);
    setGpr(dv, base, 2, 0x7008n);
    setGpr(dv, base, 3, 0x700Cn);
    setGpr(dv, base, 4, 5n);
    setGpr(dv, base, 5, 0x7010n);
    dv.setBigInt64(0x7000, -5n, true);
    dv.setInt32(0x7008, -5, true);
    dv.setUint32(0x700C, 0xFFFFFFFB, true);
    dv.setBigUint64(0x7010, 12n, true);
  });
  assert.equal(r.exitReason, 1n, 'ARM64 atomic min/max exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 10), 0xFFFFFFFFFFFFFFFBn, 'ldsmax old = -5');
  assert.equal(r.dv.getBigInt64(0x7000, true), 3n, 'ldsmax mem = 3');
  assert.equal(getGpr(r.dv, r.statePtr, 11) & 0xFFFFFFFFn, 0xFFFFFFFBn, 'ldsmin old = -5');
  assert.equal(r.dv.getInt32(0x7008, true), -5, 'ldsmin mem = -5');
  assert.equal(getGpr(r.dv, r.statePtr, 12) & 0xFFFFFFFFn, 0xFFFFFFFBn, 'ldumax old = 0xFFFFFFFB');
  assert.equal(r.dv.getUint32(0x700C, true), 0xFFFFFFFB, 'ldumax mem = 0xFFFFFFFB');
  assert.equal(getGpr(r.dv, r.statePtr, 13), 12n, 'ldumin old = 12');
  assert.equal(r.dv.getBigUint64(0x7010, true), 5n, 'ldumin mem = 5');
  console.log('[V8 PASS] ARM64 LSE LDSMAX/LDSMIN/LDUMAX/LDUMIN');
}

// 13. RISC-V 64 A-extension atomic min/max (AMOMIN/AMOMAX/AMOMINU/AMOMAXU)
{
  const r = runWasm(path.join(outDir, 'fexir_rv64_atomic_minmax.wasm'), (dv, base) => {
    setGpr(dv, base, 10, 0x7000n);
    setGpr(dv, base, 11, 3n);
    setGpr(dv, base, 12, 0x7004n);
    setGpr(dv, base, 13, 0x7008n);
    setGpr(dv, base, 14, 0x700Cn);
    setGpr(dv, base, 15, 0x7010n);
    setGpr(dv, base, 16, 0x7018n);
    setGpr(dv, base, 17, 12n);
    dv.setInt32(0x7000, -5, true);
    dv.setInt32(0x7004, -5, true);
    dv.setUint32(0x7008, 0xFFFFFFFB, true);
    dv.setUint32(0x700C, 0xFFFFFFFB, true);
    dv.setBigInt64(0x7010, -5n, true);
    dv.setBigInt64(0x7018, 5n, true);
  });
  assert.equal(r.exitReason, 1n, 'RV64 atomic min/max exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 20), 0xFFFFFFFFFFFFFFFBn, 'amomin.w old = sign_ext(-5)');
  assert.equal(r.dv.getInt32(0x7000, true), -5, 'amomin.w mem = -5');
  assert.equal(getGpr(r.dv, r.statePtr, 21), 0xFFFFFFFFFFFFFFFBn, 'amomax.w old = sign_ext(-5)');
  assert.equal(r.dv.getInt32(0x7004, true), 3, 'amomax.w mem = 3');
  assert.equal(getGpr(r.dv, r.statePtr, 22), 0xFFFFFFFFFFFFFFFBn, 'amominu.w old = sign_ext(0xFFFFFFFB)');
  assert.equal(r.dv.getUint32(0x7008, true), 3, 'amominu.w mem = 3');
  assert.equal(getGpr(r.dv, r.statePtr, 23), 0xFFFFFFFFFFFFFFFBn, 'amomaxu.w old = sign_ext(0xFFFFFFFB)');
  assert.equal(r.dv.getUint32(0x700C, true), 0xFFFFFFFB, 'amomaxu.w mem = 0xFFFFFFFB');
  assert.equal(getGpr(r.dv, r.statePtr, 24), 0xFFFFFFFFFFFFFFFBn, 'amomin.d old = -5');
  assert.equal(r.dv.getBigInt64(0x7010, true), -5n, 'amomin.d mem = -5');
  assert.equal(getGpr(r.dv, r.statePtr, 25), 5n, 'amomax.d old = 5');
  assert.equal(r.dv.getBigInt64(0x7018, true), 12n, 'amomax.d mem = 12');
  console.log('[V8 PASS] RISC-V 64 AMOMIN/AMOMAX/AMOMINU/AMOMAXU');
}

// 14. ARM64 CLZ/CLS (32/64-bit) + CASB/CASH
{
  const r = runWasm(path.join(outDir, 'fexir_arm64_bitcount_cas.wasm'), (dv, base) => {
    setGpr(dv, base, 0, 0n);
    setGpr(dv, base, 1, 0x00100000n);
    setGpr(dv, base, 2, 0n);
    setGpr(dv, base, 3, 0xFFFFFFFFn);
    setGpr(dv, base, 4, 0x8000000000000000n);
    setGpr(dv, base, 5, 0x12n);
    setGpr(dv, base, 6, 0x34n);
    setGpr(dv, base, 7, 0x7000n);
    setGpr(dv, base, 15, 0x7002n);
    setGpr(dv, base, 16, 0x1234n);
    setGpr(dv, base, 17, 0x5678n);
    dv.setUint8(0x7000, 0x12);
    dv.setUint16(0x7002, 0x1234, true);
  });
  assert.equal(r.exitReason, 1n, 'ARM64 bitcount/cas exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 10), 32n, 'clz w10, 0 = 32');
  assert.equal(getGpr(r.dv, r.statePtr, 11), 11n, 'clz w11, 0x00100000 = 11');
  assert.equal(getGpr(r.dv, r.statePtr, 12), 31n, 'cls w12, 0 = 31');
  assert.equal(getGpr(r.dv, r.statePtr, 13), 31n, 'cls w13, -1 = 31');
  assert.equal(getGpr(r.dv, r.statePtr, 14), 0n, 'cls x14, INT64_MIN = 0');
  assert.equal(getGpr(r.dv, r.statePtr, 5) & 0xFFn, 0x12n, 'casb w5 old = 0x12');
  assert.equal(r.dv.getUint8(0x7000), 0x34, 'casb mem = 0x34');
  assert.equal(getGpr(r.dv, r.statePtr, 16) & 0xFFFFn, 0x1234n, 'cash w16 old = 0x1234');
  assert.equal(r.dv.getUint16(0x7002, true), 0x5678, 'cash mem = 0x5678');
  console.log('[V8 PASS] ARM64 CLZ/CLS + CASB/CASH');
}

// 15. RISC-V 64 Zbb bitmanip
{
  const r = runWasm(path.join(outDir, 'fexir_rv64_zbb.wasm'), (dv, base) => {
    setGpr(dv, base, 10, 0x00000000000080F0n);
    setGpr(dv, base, 11, 0xFFFFFFFFFFFFFFFBn); // -5
    setGpr(dv, base, 12, 3n);
    setGpr(dv, base, 13, 8n);
  });
  assert.equal(r.exitReason, 1n, 'RV64 Zbb exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 20), 48n, 'clz x20 = 48');
  assert.equal(getGpr(r.dv, r.statePtr, 21), 4n, 'ctz x21 = 4');
  assert.equal(getGpr(r.dv, r.statePtr, 22), 5n, 'cpop x22 = 5');
  assert.equal(getGpr(r.dv, r.statePtr, 23), 0xFFFFFFFFFFFFFFF0n, 'sext.b x23');
  assert.equal(getGpr(r.dv, r.statePtr, 24), 0xFFFFFFFFFFFF80F0n, 'sext.h x24');
  assert.equal(getGpr(r.dv, r.statePtr, 25), 0x80F0n, 'zext.h x25');
  assert.equal(getGpr(r.dv, r.statePtr, 26), 0xFFFFFFFFFFFFFFFBn, 'min(-5, 3) = -5');
  assert.equal(getGpr(r.dv, r.statePtr, 27), 3n, 'max(-5, 3) = 3');
  assert.equal(getGpr(r.dv, r.statePtr, 28), 0xFFFFFFFFFFFFFFF8n, 'andn(-5, 3) = ~3 & -5');
  assert.equal(getGpr(r.dv, r.statePtr, 29), 0x80F000n, 'rol(0x80F0, 8)');
  assert.equal(getGpr(r.dv, r.statePtr, 30), 0xF080000000000000n, 'rev8(0x80F0)');
  assert.equal(getGpr(r.dv, r.statePtr, 31), 0x80Fn, 'rori(0x80F0, 4)');
  console.log('[V8 PASS] RISC-V 64 Zbb CLZ/CTZ/CPOP/SEXT/ZEXT/MIN/MAX/ANDN/ROL/REV8/RORI');
}

// 16. ARM32 A32 SDIV/UDIV, BFI/BFC, REV/REV16/REVSH
{
  const r = runWasm(path.join(outDir, 'fexir_arm32_bitops_div.wasm'), (dv, base) => {
    setGpr(dv, base, 0, 0xFFFFFFE2n); // -30
    setGpr(dv, base, 1, 5n);
    setGpr(dv, base, 2, 0x1234560An);
    setGpr(dv, base, 3, 0x8001n);
  });
  assert.equal(r.exitReason, 1n, 'ARM32 bitops/div exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 4) & 0xFFFFFFFFn, 0xFFFFFFFAn, 'sdiv(-30, 5) = -6');
  assert.equal(getGpr(r.dv, r.statePtr, 5) & 0xFFFFFFFFn, 0x03A41135n, 'udiv(0x1234560A, 5)');
  assert.equal(getGpr(r.dv, r.statePtr, 6) & 0xFFFFFFFFn, 0xE2FFFFFFn, 'rev(0xFFFFFFE2)');
  assert.equal(getGpr(r.dv, r.statePtr, 8) & 0xFFFFFFFFn, 0xFFFFE2FFn, 'rev16(0xFFFFFFE2)');
  assert.equal(getGpr(r.dv, r.statePtr, 9) & 0xFFFFFFFFn, 0x00000180n, 'revsh(0x8001)');
  assert.equal(getGpr(r.dv, r.statePtr, 0) & 0xFFFFFFFFn, 0xFFFFFA02n, 'bfi+bfc on r0');
  console.log('[V8 PASS] ARM32 A32 SDIV/UDIV/BFI/BFC/REV/REV16/REVSH');
}

// 17. ARM64 AdvSIMD SMAX/UMIN/CNT/ABS/NEG/NOT
{
  const r = runWasm(path.join(outDir, 'fexir_arm64_neon_ops.wasm'), (dv, base) => {
    const v1 = [-5, 3, -100, 7];
    const v2 = [2, -1, 50, 0x0F];
    for (let i = 0; i < 4; ++i) {
      dv.setInt32(base + OFFSETS.xmm + 1 * 16 + i * 4, v1[i], true);
      dv.setInt32(base + OFFSETS.xmm + 2 * 16 + i * 4, v2[i], true);
    }
  });
  assert.equal(r.exitReason, 1n, 'ARM64 NEON ops exitReason');
  assert.deepEqual(
    [0, 1, 2, 3].map((i) => r.dv.getInt32(r.statePtr + OFFSETS.xmm + 3 * 16 + i * 4, true)),
    [2, 3, 50, 15],
    'smax.4s'
  );
  assert.deepEqual(
    [0, 1, 2, 3].map((i) => r.dv.getUint32(r.statePtr + OFFSETS.xmm + 4 * 16 + i * 4, true)),
    [2, 3, 50, 7],
    'umin.4s'
  );
  assert.equal(r.dv.getUint8(r.statePtr + OFFSETS.xmm + 5 * 16 + 4), 2, 'cnt.16b byte 4 (val=3 -> 2)');
  assert.deepEqual(
    [0, 1, 2, 3].map((i) => r.dv.getInt32(r.statePtr + OFFSETS.xmm + 6 * 16 + i * 4, true)),
    [5, 3, 100, 7],
    'abs.4s'
  );
  assert.deepEqual(
    [0, 1, 2, 3].map((i) => r.dv.getInt32(r.statePtr + OFFSETS.xmm + 7 * 16 + i * 4, true)),
    [5, -3, 100, -7],
    'neg.4s'
  );
  assert.equal(r.dv.getUint32(r.statePtr + OFFSETS.xmm + 8 * 16 + 12, true), 0xFFFFFFF0, 'not.16b');
  console.log('[V8 PASS] ARM64 AdvSIMD SMAX/UMIN/CNT/ABS/NEG/NOT');
}

// 18. ARM32 A32 register-offset LDR/STR/LDRB/STRB
{
  const r = runWasm(path.join(outDir, 'fexir_arm32_reg_ldrstr.wasm'), (dv, base) => {
    setGpr(dv, base, 1, 0x38000n);
    setGpr(dv, base, 2, 3n);
    setGpr(dv, base, 3, 0xCAFEBABEn);
    setGpr(dv, base, 5, 0x12345678n);
  });
  assert.equal(r.exitReason, 1n, 'ARM32 reg-offset LDR/STR exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 4) & 0xFFFFFFFFn, 0xCAFEBABEn, 'ldr r4, [r1, r2, lsl #2]');
  assert.equal(getGpr(r.dv, r.statePtr, 6) & 0xFFFFFFFFn, 0x12345678n, 'ldr r6, [r1, -r2, lsl #2]');
  assert.equal(getGpr(r.dv, r.statePtr, 1) & 0xFFFFFFFFn, 0x38003n, 'strb pre-index writeback r1 += r2');
  assert.equal(getGpr(r.dv, r.statePtr, 8) & 0xFFFFFFFFn, 0xBEn, 'ldrb r8, [r1]');
  console.log('[V8 PASS] ARM32 A32 register-offset LDR/STR/LDRB/STRB');
}

// 19. ARM64 UBFM/SBFM (LSL/LSR/ASR/SBFIZ), EXTR (ROR), MNEG, CSETM, BIC, ADD/SUB shifted
{
  const r = runWasm(path.join(outDir, 'fexir_arm64_bitfield_compound.wasm'));
  assert.equal(r.exitReason, 1n, 'ARM64 bitfield/compound exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 1), 0x12340n, 'lsl x1, x0, #4');
  assert.equal(getGpr(r.dv, r.statePtr, 2), 0x48D0n, 'lsr x2, x1, #2');
  assert.equal(getGpr(r.dv, r.statePtr, 4), 0xFFFFFFFFFFFFFFF0n, 'asr x4, -256, #4 = -16');
  assert.equal(getGpr(r.dv, r.statePtr, 5), 0xFFFFFFFFFFFFF850n, 'sbfiz x5, 0x85, #4, #8 = -1968');
  assert.equal(getGpr(r.dv, r.statePtr, 7), 0x4000000000000123n, 'ror x7, 0x1234, #4');
  assert.equal(getGpr(r.dv, r.statePtr, 9), 0xFFFFFFFFFFF68AFCn, 'mneg x9, 0x85, 0x1234');
  assert.equal(getGpr(r.dv, r.statePtr, 10), 0xFFFFFFFFFFFFFFFFn, 'csetm x10, ne');
  assert.equal(getGpr(r.dv, r.statePtr, 11), 0x1230n, 'bic x11, 0x1234, 0x85');
  assert.equal(getGpr(r.dv, r.statePtr, 12), 0x165Cn, 'add x12, 0x1234, 0x85, lsl #3');
  assert.equal(getGpr(r.dv, r.statePtr, 13), 0x1020n, 'sub w13, w0, w6, lsl #2');
  console.log('[V8 PASS] ARM64 LSL/LSR/ASR/SBFIZ/ROR/MNEG/CSETM/BIC/ADD-shifted/SUB-shifted');
}

// 20. ARM64 AdvSIMD ZIP1/ZIP2/TRN1/TRN2 (128-bit) and UZP1/UZP2 (64-bit)
{
  const r = runWasm(path.join(outDir, 'fexir_arm64_neon_permute.wasm'), (dv, base) => {
    for (let i = 0; i < 4; ++i) {
      dv.setUint32(base + OFFSETS.xmm + 1 * 16 + i * 4, i + 1, true);
      dv.setUint32(base + OFFSETS.xmm + 2 * 16 + i * 4, (i + 1) * 10, true);
    }
  });
  assert.equal(r.exitReason, 1n, 'ARM64 NEON permute exitReason');
  const read4s = (reg) => [0, 1, 2, 3].map((i) => r.dv.getUint32(r.statePtr + OFFSETS.xmm + reg * 16 + i * 4, true));
  assert.deepEqual(read4s(3), [1, 10, 2, 20], 'zip1.4s');
  assert.deepEqual(read4s(4), [3, 30, 4, 40], 'zip2.4s');
  assert.deepEqual(read4s(5), [1, 10, 3, 30], 'trn1.4s');
  assert.deepEqual(read4s(6), [2, 20, 4, 40], 'trn2.4s');
  assert.deepEqual(read4s(7), [1, 10, 0, 0], 'uzp1.2s');
  assert.deepEqual(read4s(8), [2, 20, 0, 0], 'uzp2.2s');
  console.log('[V8 PASS] ARM64 AdvSIMD ZIP1/ZIP2/TRN1/TRN2/UZP1.2s/UZP2.2s');
}

// 21. ARM64 AdvSIMD REV64/REV32
{
  const r = runWasm(path.join(outDir, 'fexir_arm64_neon_rev.wasm'), (dv, base) => {
    dv.setUint32(base + OFFSETS.xmm + 1 * 16 + 0, 0x01020304, true);
    dv.setUint32(base + OFFSETS.xmm + 1 * 16 + 4, 0x05060708, true);
    dv.setUint32(base + OFFSETS.xmm + 1 * 16 + 8, 0x11121314, true);
    dv.setUint32(base + OFFSETS.xmm + 1 * 16 + 12, 0x15161718, true);
  });
  assert.equal(r.exitReason, 1n, 'ARM64 NEON rev exitReason');
  const read4s = (reg) => [0, 1, 2, 3].map((i) => r.dv.getUint32(r.statePtr + OFFSETS.xmm + reg * 16 + i * 4, true));
  assert.deepEqual(read4s(2), [0x05060708, 0x01020304, 0x15161718, 0x11121314], 'rev64.4s');
  assert.deepEqual(read4s(3), [0x03040102, 0x07080506, 0x13141112, 0x17181516], 'rev32.8h');
  assert.deepEqual(read4s(4), [0x08070605, 0x04030201, 0, 0], 'rev64.8b');
  console.log('[V8 PASS] ARM64 AdvSIMD REV64.4S/REV32.8H/REV64.8B');
}

// 22. RISC-V 64 Zba (SH1ADD/SH2ADD/SH3ADD/ADD.UW/SH2ADD.UW/SLLI.UW)
{
  const r = runWasm(path.join(outDir, 'fexir_rv64_zba.wasm'), (dv, base) => {
    setGpr(dv, base, 10, 0xFFFFFFFF00000005n);
    setGpr(dv, base, 11, 100n);
  });
  assert.equal(r.exitReason, 1n, 'RISC-V Zba exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 12), 0xFFFFFFFE0000006En, 'sh1add x12');
  assert.equal(getGpr(r.dv, r.statePtr, 13), 0xFFFFFFFF00000195n, 'sh2add x13');
  assert.equal(getGpr(r.dv, r.statePtr, 14), 900n, 'sh3add x14');
  assert.equal(getGpr(r.dv, r.statePtr, 15), 105n, 'add.uw x15');
  assert.equal(getGpr(r.dv, r.statePtr, 16), 120n, 'sh2add.uw x16');
  assert.equal(getGpr(r.dv, r.statePtr, 17), 80n, 'slli.uw x17');
  console.log('[V8 PASS] RISC-V 64 Zba SH1ADD/SH2ADD/SH3ADD/ADD.UW/SH2ADD.UW/SLLI.UW');
}

// 23. ARM64 AdvSIMD TBL (1/2/4-reg) & TBX (1/2-reg)
{
  const idx = [0, 15, 16, 31, 32, 47, 48, 63, 64, 255, 5, 20, 35, 50, 1, 17];
  const r = runWasm(path.join(outDir, 'fexir_arm64_neon_tbl.wasm'), (dv, base) => {
    for (let t = 0; t < 4; ++t) {
      for (let i = 0; i < 16; ++i) {
        dv.setUint8(base + OFFSETS.xmm + t * 16 + i, ((t + 1) << 4) + i);
      }
    }
    for (let i = 0; i < 16; ++i) {
      dv.setUint8(base + OFFSETS.xmm + 4 * 16 + i, idx[i]);
      dv.setUint8(base + OFFSETS.xmm + 5 * 16 + i, 0xAA);
      dv.setUint8(base + OFFSETS.xmm + 6 * 16 + i, 0xBB);
    }
  });
  assert.equal(r.exitReason, 1n, 'ARM64 NEON TBL/TBX exitReason');
  const read16b = (reg) => Array.from({ length: 16 }, (_, i) => r.dv.getUint8(r.statePtr + OFFSETS.xmm + reg * 16 + i));
  assert.deepEqual(read16b(7), [0x10, 0x1F, 0, 0, 0, 0, 0, 0, 0, 0, 0x15, 0, 0, 0, 0x11, 0], 'tbl.16b (1-reg)');
  assert.deepEqual(read16b(8), [0x10, 0x1F, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0], 'tbl.8b (1-reg)');
  assert.deepEqual(read16b(9), [0x10, 0x1F, 0x20, 0x2F, 0, 0, 0, 0, 0, 0, 0x15, 0x24, 0, 0, 0x11, 0x21], 'tbl.16b (2-reg)');
  assert.deepEqual(read16b(10), [0x10, 0x1F, 0x20, 0x2F, 0x30, 0x3F, 0x40, 0x4F, 0, 0, 0x15, 0x24, 0x33, 0x42, 0x11, 0x21], 'tbl.16b (4-reg)');
  assert.deepEqual(read16b(5), [0x10, 0x1F, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0x15, 0xAA, 0xAA, 0xAA, 0x11, 0xAA], 'tbx.16b (1-reg)');
  assert.deepEqual(read16b(6), [0x10, 0x1F, 0x20, 0x2F, 0xBB, 0xBB, 0xBB, 0xBB, 0xBB, 0xBB, 0x15, 0x24, 0xBB, 0xBB, 0x11, 0x21], 'tbx.16b (2-reg)');
  console.log('[V8 PASS] ARM64 AdvSIMD TBL/TBX (1/2/4-reg + 8B)');
}

// 24. RISC-V 64 Zbs (BSETI/BCLRI/BINVI/BEXTI/BSET/BEXT/BCLR/BINV)
{
  const r = runWasm(path.join(outDir, 'fexir_rv64_zbs.wasm'), (dv, base) => {
    setGpr(dv, base, 10, 0x100n);
    setGpr(dv, base, 11, 68n); // shamt mod 64 = 4
  });
  assert.equal(r.exitReason, 1n, 'RISC-V Zbs exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 12), 0x10000000100n, 'bseti x12');
  assert.equal(getGpr(r.dv, r.statePtr, 13), 0x10000000000n, 'bclri x13');
  assert.equal(getGpr(r.dv, r.statePtr, 14), 0x10000000001n, 'binvi x14');
  assert.equal(getGpr(r.dv, r.statePtr, 15), 1n, 'bexti x15');
  assert.equal(getGpr(r.dv, r.statePtr, 16), 0x10000000011n, 'bset x16');
  assert.equal(getGpr(r.dv, r.statePtr, 17), 1n, 'bext x17');
  assert.equal(getGpr(r.dv, r.statePtr, 18), 0x10000000001n, 'bclr x18');
  assert.equal(getGpr(r.dv, r.statePtr, 19), 0x10000000011n, 'binv x19');
  console.log('[V8 PASS] RISC-V 64 Zbs BSETI/BCLRI/BINVI/BEXTI/BSET/BEXT/BCLR/BINV');
}

// 25. ARM64 OP_WASMBITSELECT (64-bit Pattern A/C, 32-bit Pattern A) + REV32
{
  const x1 = 0x1122334455667788n;
  const x2 = 0xaabbccddeeff0011n;
  const x3 = 0x0f0f0f0ff0f0f0f0n;
  const expected64 = (x1 & x3) | (x2 & ~x3);
  const expected32 = expected64 & 0xffffffffn;
  const expectedRev32 = 0x4433221188776655n;
  const r = runWasm(path.join(outDir, 'fexir_arm64_bitselect_rev32.wasm'), (dv, base) => {
    setGpr(dv, base, 1, x1);
    setGpr(dv, base, 2, x2);
    setGpr(dv, base, 3, x3);
  });
  assert.equal(r.exitReason, 1n, 'ARM64 BitSelect/REV32 exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 0), expected64, 'ARM64 64-bit BitSelect Pattern A (x0)');
  assert.equal(getGpr(r.dv, r.statePtr, 8), expected32, 'ARM64 32-bit BitSelect Pattern A (w8)');
  assert.equal(getGpr(r.dv, r.statePtr, 11), expected64, 'ARM64 64-bit BitSelect Pattern C (x11)');
  assert.equal(getGpr(r.dv, r.statePtr, 12), expectedRev32, 'ARM64 REV32 (x12)');
  console.log('[V8 PASS] ARM64 OP_WASMBITSELECT (64-bit/32-bit) + REV32');
}

// 26. RISC-V 64 OP_WASMBITSELECT (Pattern C)
{
  const a0 = 0x0123456789abcdefn;
  const a1 = 0xfedcba9876543210n;
  const a2 = 0x00ff00ff00ff00ffn;
  const expected = (a0 & a2) | (a1 & ~a2);
  const r = runWasm(path.join(outDir, 'fexir_rv64_bitselect.wasm'), (dv, base) => {
    setGpr(dv, base, 10, a0);
    setGpr(dv, base, 11, a1);
    setGpr(dv, base, 12, a2);
  });
  assert.equal(r.exitReason, 1n, 'RISC-V BitSelect exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 13), expected, 'RISC-V 64 BitSelect (a3)');
  console.log('[V8 PASS] RISC-V 64 OP_WASMBITSELECT');
}

// 27. ARM64 OP_WASMEXTENDALU (SXTW #2, UXTW #3, UXTH #0)
{
  const x1 = 0x1000000000000000n;
  const x2 = 0xdeadbeef80000004n; // low 32 = 0x80000004 (-2147483644 signed, 0x80000004 unsigned)
  const r = runWasm(path.join(outDir, 'fexir_arm64_extend_alu.wasm'), (dv, base) => {
    setGpr(dv, base, 1, x1);
    setGpr(dv, base, 2, x2);
  });
  assert.equal(r.exitReason, 1n, 'ARM64 ExtendALU exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 0), BigInt.asUintN(64, x1 + (BigInt.asIntN(32, x2) << 2n)), 'add x0, x1, w2, sxtw #2');
  assert.equal(getGpr(r.dv, r.statePtr, 3), BigInt.asUintN(64, x1 - ((x2 & 0xffffffffn) << 3n)), 'sub x3, x1, w2, uxtw #3');
  assert.equal(getGpr(r.dv, r.statePtr, 4), BigInt.asUintN(64, x1 + (x2 & 0xffffn)), 'add x4, x1, w2, uxth #0');
  console.log('[V8 PASS] ARM64 OP_WASMEXTENDALU (SXTW/UXTW/UXTH)');
}

// 28. RISC-V 64 Zba OP_WASMEXTENDALU (SH2ADD.UW / ADD.UW)
{
  const a0 = 0x2000000000000010n;
  const a1 = 0xffffffff80000003n;
  const r = runWasm(path.join(outDir, 'fexir_rv64_extend_alu.wasm'), (dv, base) => {
    setGpr(dv, base, 10, a0);
    setGpr(dv, base, 11, a1);
  });
  assert.equal(r.exitReason, 1n, 'RISC-V ExtendALU exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 12), BigInt.asUintN(64, a0 + ((a1 & 0xffffffffn) << 2n)), 'sh2add.uw a2');
  assert.equal(getGpr(r.dv, r.statePtr, 13), BigInt.asUintN(64, a0 + (a1 & 0xffffffffn)), 'add.uw a3');
  console.log('[V8 PASS] RISC-V 64 OP_WASMEXTENDALU (SH2ADD.UW/ADD.UW)');
}

// 29. ARM64 OP_WASMMINMAX + AND/CBZ -> TSTZ
{
  const r = runWasm(path.join(outDir, 'fexir_arm64_minmax_tst.wasm'), (dv, base) => {
    setGpr(dv, base, 1, BigInt.asUintN(64, -5n));
    setGpr(dv, base, 2, 3n);
  });
  assert.equal(r.exitReason, 1n, 'ARM64 MinMax/TSTZ exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 0), BigInt.asUintN(64, 95n), 'cmp+csel lt SMIN (-5) + 100 (tstnz)');
  assert.equal(getGpr(r.dv, r.statePtr, 3), BigInt.asUintN(64, -5n), 'cmp+csel hi UMAX (-5 unsigned)');
  assert.equal(getGpr(r.dv, r.statePtr, 4), 3n, 'cmp+csel gt 32-bit SMAX (3)');
  console.log('[V8 PASS] ARM64 OP_WASMMINMAX + AND/CBZ->TSTZ');
}

// 30. RISC-V 64 Zbb OP_WASMMINMAX + ANDI/BEQZ -> TSTZ
{
  const r = runWasm(path.join(outDir, 'fexir_rv64_minmax_tst.wasm'), (dv, base) => {
    setGpr(dv, base, 10, BigInt.asUintN(64, -5n));
    setGpr(dv, base, 11, 3n);
  });
  assert.equal(r.exitReason, 1n, 'RISC-V MinMax/TSTZ exitReason');
  assert.equal(getGpr(r.dv, r.statePtr, 12), 95n, 'rv64 min (-5) + 100 (tstnz)');
  assert.equal(getGpr(r.dv, r.statePtr, 13), 3n, 'rv64 max (3)');
  assert.equal(getGpr(r.dv, r.statePtr, 14), 3n, 'rv64 minu (3)');
  assert.equal(getGpr(r.dv, r.statePtr, 15), BigInt.asUintN(64, -5n), 'rv64 maxu (-5 unsigned)');
  console.log('[V8 PASS] RISC-V 64 OP_WASMMINMAX + ANDI/BEQZ->TSTZ');
}

// 31. OP_WASMABS across ARM64, RISC-V 64, and x86_64
{
  const rArm = runWasm(path.join(outDir, 'fexir_arm64_abs.wasm'), (dv, base) => {
    setGpr(dv, base, 1, BigInt.asUintN(64, -1234567890123n));
    setGpr(dv, base, 2, BigInt.asUintN(64, -42n));
  });
  assert.equal(rArm.exitReason, 1n, 'ARM64 Abs exitReason');
  assert.equal(getGpr(rArm.dv, rArm.statePtr, 0), 1234567890123n, 'ARM64 abs64(-1234567890123)');
  assert.equal(getGpr(rArm.dv, rArm.statePtr, 3), 42n, 'ARM64 abs32(-42)');

  const rRv = runWasm(path.join(outDir, 'fexir_rv64_abs.wasm'), (dv, base) => {
    setGpr(dv, base, 10, BigInt.asUintN(64, -9876543210n));
    setGpr(dv, base, 13, BigInt.asUintN(64, -77n));
  });
  assert.equal(rRv.exitReason, 1n, 'RISC-V Abs exitReason');
  assert.equal(getGpr(rRv.dv, rRv.statePtr, 12), 9876543210n, 'RV64 abs64(-9876543210)');
  assert.equal(getGpr(rRv.dv, rRv.statePtr, 15), 77n, 'RV64 abs32(-77)');

  const rX86 = runWasm(path.join(outDir, 'fexir_x86_64_abs.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.gregs + 7 * 8, BigInt.asUintN(64, -321n), true); // rdi
    dv.setBigUint64(base + OFFSETS.gregs + 6 * 8, BigInt.asUintN(64, -999999999999n), true); // rsi
  });
  assert.equal(rX86.exitReason, 1n, 'x86_64 Abs exitReason');
  assert.equal(rX86.dv.getBigUint64(rX86.statePtr + OFFSETS.gregs + 0 * 8, true), 321n, 'x86_64 abs32(-321)');
  assert.equal(rX86.dv.getBigUint64(rX86.statePtr + OFFSETS.gregs + 6 * 8, true), 999999999999n, 'x86_64 abs64(-999999999999)');
  console.log('[V8 PASS] ARM64 / RISC-V 64 / x86_64 OP_WASMABS');
}

{
  const divide = (name, dividend, divisor) => runWasm(path.join(outDir, name), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x163000n, true);
    setGpr(dv, base, 0, dividend);
    setGpr(dv, base, 1, divisor);
    setGpr(dv, base, 2, 0x12345678n);
  });
  for (const dividend of [1000003n, -1000003n]) {
    const r = divide('idiv-wide.wasm', dividend, 7n);
    assert.equal(r.exitReason, 1n, 'CQO + IDIV RCX must not narrow the quotient to AL');
    assert.equal(getGpr(r.dv, r.statePtr, 0), BigInt.asUintN(64, dividend / 7n));
    assert.equal(getGpr(r.dv, r.statePtr, 2), BigInt.asUintN(64, dividend % 7n));
  }
  const b = divide('idiv-byte.wasm', 0x123400ffn, 2n);
  assert.equal(b.exitReason, 1n);
  assert.equal(getGpr(b.dv, b.statePtr, 0), 0x1234017fn);
  for (const dividend of [256n, -258n]) {
    const r = divide('idiv-byte.wasm', dividend, 2n);
    assert.equal(r.exitReason, 6n, 'IDIV CL must still fault for an oversized signed quotient');
    assert.equal(getGpr(r.dv, r.statePtr, 0), BigInt.asUintN(64, dividend));
    assert.equal(getGpr(r.dv, r.statePtr, 2), 0x12345678n);
  }
  console.log('[V8 PASS] CQO + IDIV RCX and byte quotient fault boundaries');
}

// 32. OP_WASMTHREEWAYCMP + Relaxed SIMD FMA
{
  const check3 = (w1, w2, x4, x5, expW0, expX8) => {
    const r = runWasm(path.join(outDir, 'fexir_arm64_threeway.wasm'), (dv, base) => {
      setGpr(dv, base, 1, BigInt.asUintN(64, BigInt(w1)));
      setGpr(dv, base, 2, BigInt.asUintN(64, BigInt(w2)));
      setGpr(dv, base, 4, BigInt.asUintN(64, BigInt(x4)));
      setGpr(dv, base, 5, BigInt.asUintN(64, BigInt(x5)));
    });
    assert.equal(r.exitReason, 1n, 'ARM64 ThreeWayCmp exitReason');
    assert.equal(getGpr(r.dv, r.statePtr, 0), BigInt.asUintN(32, BigInt(expW0)));
    assert.equal(getGpr(r.dv, r.statePtr, 8), BigInt.asUintN(64, BigInt(expX8)));
  };
  check3(-0x80000000, 0x7fffffff, 0n, 0xffffffffffffffffn, -1, -1n);
  check3(42, 42, 123n, 123n, 0, 0n);
  check3(100, -5, 0xffffffffffffffffn, 0n, 1, 1n);

  const rFma = runWasm(path.join(outDir, 'fexir_arm64_relaxed_fma.wasm'), (dv, base) => {
    // v0 = [1.5, 2.5], v1 = [3.0, 4.0], v2 = [5.0, 6.0] => v0 = [16.5, 26.5]
    dv.setFloat64(base + OFFSETS.xmm + 0 * 16 + 0, 1.5, true);
    dv.setFloat64(base + OFFSETS.xmm + 0 * 16 + 8, 2.5, true);
    dv.setFloat64(base + OFFSETS.xmm + 1 * 16 + 0, 3.0, true);
    dv.setFloat64(base + OFFSETS.xmm + 1 * 16 + 8, 4.0, true);
    dv.setFloat64(base + OFFSETS.xmm + 2 * 16 + 0, 5.0, true);
    dv.setFloat64(base + OFFSETS.xmm + 2 * 16 + 8, 6.0, true);
    // v3 = [10, 20, 30, 40], v4 = [2, 3, 4, 5], v5 = [1.5, 2.5, 3.5, 4.5] => v3 = [13, 27.5, 44, 62.5]
    for (let i = 0; i < 4; ++i) {
      dv.setFloat32(base + OFFSETS.xmm + 3 * 16 + i * 4, (i + 1) * 10, true);
      dv.setFloat32(base + OFFSETS.xmm + 4 * 16 + i * 4, i + 2, true);
      dv.setFloat32(base + OFFSETS.xmm + 5 * 16 + i * 4, i + 1.5, true);
    }
    // v6 = [20.0, 30.0], v7 = [3.0, 4.0], v8 = [5.0, 6.0] => v6 = [5.0, 6.0]
    dv.setFloat64(base + OFFSETS.xmm + 6 * 16 + 0, 20.0, true);
    dv.setFloat64(base + OFFSETS.xmm + 6 * 16 + 8, 30.0, true);
    dv.setFloat64(base + OFFSETS.xmm + 7 * 16 + 0, 3.0, true);
    dv.setFloat64(base + OFFSETS.xmm + 7 * 16 + 8, 4.0, true);
    dv.setFloat64(base + OFFSETS.xmm + 8 * 16 + 0, 5.0, true);
    dv.setFloat64(base + OFFSETS.xmm + 8 * 16 + 8, 6.0, true);
    // v9 = [10, 20, 30, 40], v10 = [2, 3, 4, 5], v11 = [1.5, 2.5, 3.5, 4.5] => v9 = [7, 12.5, 16, 17.5]
    for (let i = 0; i < 4; ++i) {
      dv.setFloat32(base + OFFSETS.xmm + 9 * 16 + i * 4, (i + 1) * 10, true);
      dv.setFloat32(base + OFFSETS.xmm + 10 * 16 + i * 4, i + 2, true);
      dv.setFloat32(base + OFFSETS.xmm + 11 * 16 + i * 4, i + 1.5, true);
    }
  });
  assert.equal(rFma.exitReason, 1n, 'ARM64 Relaxed FMA exitReason');
  assert.equal(rFma.dv.getFloat64(rFma.statePtr + OFFSETS.xmm + 0 * 16 + 0, true), 16.5);
  assert.equal(rFma.dv.getFloat64(rFma.statePtr + OFFSETS.xmm + 0 * 16 + 8, true), 26.5);
  assert.equal(rFma.dv.getFloat32(rFma.statePtr + OFFSETS.xmm + 3 * 16 + 0, true), 13.0);
  assert.equal(rFma.dv.getFloat32(rFma.statePtr + OFFSETS.xmm + 3 * 16 + 4, true), 27.5);
  assert.equal(rFma.dv.getFloat32(rFma.statePtr + OFFSETS.xmm + 3 * 16 + 8, true), 44.0);
  assert.equal(rFma.dv.getFloat32(rFma.statePtr + OFFSETS.xmm + 3 * 16 + 12, true), 62.5);
  assert.equal(rFma.dv.getFloat64(rFma.statePtr + OFFSETS.xmm + 6 * 16 + 0, true), 5.0);
  assert.equal(rFma.dv.getFloat64(rFma.statePtr + OFFSETS.xmm + 6 * 16 + 8, true), 6.0);
  assert.equal(rFma.dv.getFloat32(rFma.statePtr + OFFSETS.xmm + 9 * 16 + 0, true), 7.0);
  assert.equal(rFma.dv.getFloat32(rFma.statePtr + OFFSETS.xmm + 9 * 16 + 4, true), 12.5);
  assert.equal(rFma.dv.getFloat32(rFma.statePtr + OFFSETS.xmm + 9 * 16 + 8, true), 16.0);
  assert.equal(rFma.dv.getFloat32(rFma.statePtr + OFFSETS.xmm + 9 * 16 + 12, true), 17.5);
  console.log('[V8 PASS] ARM64 OP_WASMTHREEWAYCMP + Relaxed SIMD FMA (FMLA + FMLS)');
}

// 33. OP_WASMXORMUL across ARM64 / RISC-V 64 / x86_64
{
  const fnvPrime = 0x100000001b3n;
  const x1 = 0xcbf29ce484222325n;
  const x2 = 0x5an;
  const exp64 = BigInt.asUintN(64, (x1 ^ x2) * fnvPrime);
  const exp32 = BigInt.asUintN(32, (0x12345678n ^ 0x0f0f0f0fn) * 0x9e3779b1n);

  const rArm = runWasm(path.join(outDir, 'fexir_arm64_xormul.wasm'), (dv, base) => {
    setGpr(dv, base, 1, x1);
    setGpr(dv, base, 2, x2);
    setGpr(dv, base, 3, fnvPrime);
    setGpr(dv, base, 5, 0x12345678n);
    setGpr(dv, base, 6, 0x0f0f0f0fn);
    setGpr(dv, base, 7, 0x9e3779b1n);
  });
  assert.equal(rArm.exitReason, 1n, 'ARM64 XorMul exitReason');
  assert.equal(getGpr(rArm.dv, rArm.statePtr, 0), exp64, 'ARM64 eor+mul 64-bit');
  assert.equal(getGpr(rArm.dv, rArm.statePtr, 4), exp32, 'ARM64 eor+mul 32-bit');

  const rRv = runWasm(path.join(outDir, 'fexir_rv64_xormul.wasm'), (dv, base) => {
    setGpr(dv, base, 11, x1);
    setGpr(dv, base, 12, x2);
    setGpr(dv, base, 13, fnvPrime);
  });
  assert.equal(rRv.exitReason, 1n, 'RISC-V XorMul exitReason');
  assert.equal(getGpr(rRv.dv, rRv.statePtr, 10), exp64, 'RV64 xor+mul 64-bit');

  const rX64 = runWasm(path.join(outDir, 'fexir_x86_64_xormul.wasm'), (dv, base) => {
    setGpr(dv, base, 0, x1); // rax
    setGpr(dv, base, 6, x2); // rsi
    setGpr(dv, base, 2, fnvPrime); // rdx
  });
  assert.equal(rX64.exitReason, 1n, 'x86_64 XorMul exitReason');
  assert.equal(getGpr(rX64.dv, rX64.statePtr, 0), exp64, 'x86_64 xor+imul 64-bit');
  console.log('[V8 PASS] ARM64 / RISC-V 64 / x86_64 OP_WASMXORMUL');
}

// 34. CondJump(OP_WASMTHREEWAYCMP, 0) folding + RISC-V 64 in-region leaf JAL/RET
{
  const checkFold = (w1, w2, expW0) => {
    const r = runWasm(path.join(outDir, 'fexir_arm64_fold_threeway.wasm'), (dv, base) => {
      setGpr(dv, base, 1, BigInt.asUintN(64, BigInt(w1)));
      setGpr(dv, base, 2, BigInt.asUintN(64, BigInt(w2)));
    });
    assert.equal(r.exitReason, 1n, 'ARM64 FoldThreeWay exitReason');
    assert.equal(getGpr(r.dv, r.statePtr, 0), BigInt(expW0));
  };
  checkFold(50, 10, 20);
  checkFold(-1, 5, 10);
  checkFold(42, 42, 10);

  const rRvLeaf = runWasm(path.join(outDir, 'fexir_rv64_leaf_jal.wasm'), (dv, base) => {
    setGpr(dv, base, 10, 2n);
  });
  assert.equal(rRvLeaf.exitReason, 1n, 'RV64 self-recursive JAL exitReason');
  assert.equal(getGpr(rRvLeaf.dv, rRvLeaf.statePtr, 10), 0n, 'RV64 self-recursive JAL reaches ecall with a0=0');
  console.log('[V8 PASS] ARM64 CondJump(ThreeWayCmp, 0) fold + RISC-V 64 self-recursive JAL/RET');
}

// 35. OP_WASMMASKALU across ARM64 / RISC-V 64 / x86_64 + FoldSubWithFlagsBranch (SUBS + B.LT)
{
  const rArm = runWasm(path.join(outDir, 'fexir_arm64_maskalu.wasm'), (dv, base) => {
    setGpr(dv, base, 1, 0x12345678n);
    setGpr(dv, base, 2, 0x100n);
  });
  assert.equal(rArm.exitReason, 1n);
  assert.equal(getGpr(rArm.dv, rArm.statePtr, 0), 0x178n);

  const rRv = runWasm(path.join(outDir, 'fexir_rv64_maskalu.wasm'), (dv, base) => {
    setGpr(dv, base, 11, 0xdeadbeefn);
    setGpr(dv, base, 12, 0x55n);
  });
  assert.equal(rRv.exitReason, 1n);
  assert.equal(getGpr(rRv.dv, rRv.statePtr, 10), BigInt(0xef ^ 0x55));

  const rX64 = runWasm(path.join(outDir, 'fexir_x86_64_maskalu.wasm'), (dv, base) => {
    setGpr(dv, base, 0, 0xabcdef12n); // rax
    setGpr(dv, base, 6, 0x200n);      // rsi
  });
  assert.equal(rX64.exitReason, 1n);
  assert.equal(getGpr(rX64.dv, rX64.statePtr, 0), 0x212n);

  const checkSubCmp = (w1, w2, expW0, expW3) => {
    const r = runWasm(path.join(outDir, 'fexir_arm64_subflags_cmp.wasm'), (dv, base) => {
      setGpr(dv, base, 1, BigInt.asUintN(64, BigInt(w1)));
      setGpr(dv, base, 2, BigInt.asUintN(64, BigInt(w2)));
    });
    assert.equal(r.exitReason, 1n);
    assert.equal(getGpr(r.dv, r.statePtr, 0), BigInt.asUintN(32, BigInt(expW0)));
    assert.equal(getGpr(r.dv, r.statePtr, 3), BigInt(expW3));
  };
  checkSubCmp(5, 10, -5, 2);
  checkSubCmp(20, 10, 10, 1);
  console.log('[V8 PASS] ARM64 / RISC-V 64 / x86_64 OP_WASMMASKALU + FoldSubWithFlagsBranch');
}

// 36. DirectFlatGuestMemory memarg.offset folding across ARM64 / RISC-V 64 / x86_64
{
  const bufBase = 0x20000n;
  const rArm = runWasm(path.join(outDir, 'fexir_arm64_memdisp.wasm'), (dv, base) => {
    setGpr(dv, base, 0, bufBase);
    setGpr(dv, base, 1, 0x1122334455667788n);
    setGpr(dv, base, 2, 0x99aabbccddeeff00n);
    dv.setUint32(Number(bufBase) + 8, 0xdeadbeef, true);
  });
  assert.equal(rArm.exitReason, 1n);
  assert.equal(getGpr(rArm.dv, rArm.statePtr, 3), 0x1122334455667788n);
  assert.equal(getGpr(rArm.dv, rArm.statePtr, 4), 0x99aabbccddeeff00n);
  assert.equal(getGpr(rArm.dv, rArm.statePtr, 5), 0xdeadbeefn);
  assert.equal(rArm.dv.getUint32(Number(bufBase) + 12, true), 0xdeadbeef);

  const rRv = runWasm(path.join(outDir, 'fexir_rv64_memdisp.wasm'), (dv, base) => {
    setGpr(dv, base, 10, bufBase);
    setGpr(dv, base, 11, 0x0102030405060708n);
    dv.setInt32(Number(bufBase) + 8, -42, true);
  });
  assert.equal(rRv.exitReason, 1n);
  assert.equal(getGpr(rRv.dv, rRv.statePtr, 12), 0x0102030405060708n);
  assert.equal(getGpr(rRv.dv, rRv.statePtr, 13), BigInt.asUintN(64, -42n));
  assert.equal(rRv.dv.getInt32(Number(bufBase) + 12, true), -42);

  const rX64 = runWasm(path.join(outDir, 'fexir_x86_64_memdisp.wasm'), (dv, base) => {
    setGpr(dv, base, 7, bufBase); // rdi
    setGpr(dv, base, 6, 0xfedcba9876543210n); // rsi
    dv.setUint32(Number(bufBase) + 8, 0x13572468, true);
  });
  assert.equal(rX64.exitReason, 1n);
  assert.equal(getGpr(rX64.dv, rX64.statePtr, 0), 0xfedcba9876543210n);
  assert.equal(getGpr(rX64.dv, rX64.statePtr, 1), 0x2250010n); // syscall saves return RIP into RCX
  assert.equal(rX64.dv.getUint32(Number(bufBase) + 12, true), 0x13572468);
  console.log('[V8 PASS] ARM64 / RISC-V 64 / x86_64 DirectFlatGuestMemory memarg.offset folding');
}

// 37. VectorOps memarg.offset folding + IR Address-Add folding into LoadMem Offset
{
  const bufBase = 0x21000n;
  const rVec = runWasm(path.join(outDir, 'fexir_arm64_vecmemdisp.wasm'), (dv, base) => {
    setGpr(dv, base, 0, bufBase);
    dv.setBigUint64(Number(bufBase) + 16, 0x0123456789abcdefn, true);
    dv.setBigUint64(Number(bufBase) + 24, 0xfedcba9876543210n, true);
  });
  assert.equal(rVec.exitReason, 1n);
  assert.equal(rVec.dv.getBigUint64(Number(bufBase) + 32, true), 0x0123456789abcdefn);
  assert.equal(rVec.dv.getBigUint64(Number(bufBase) + 40, true), 0xfedcba9876543210n);

  const rAddMem = runWasm(path.join(outDir, 'fexir_x86_64_addmemdisp.wasm'), (dv, base) => {
    setGpr(dv, base, 7, bufBase); // rdi
    dv.setBigUint64(Number(bufBase) + 16, 0x1111222233334444n, true);
  });
  assert.equal(rAddMem.exitReason, 1n);
  assert.equal(getGpr(rAddMem.dv, rAddMem.statePtr, 0), 0x1111222233334444n);
  console.log('[V8 PASS] ARM64 VectorOps memarg.offset + x86_64 Add->LoadMem Offset folding');
}

// 41. Deferred OP_ADDNZCV (cmn x0, #0x1000; b.hi) and live-result OP_ADDWITHFLAGS (subs w4, w4, #1; b.ne)
{
  const cmnCases = [
    [0n, 1n],
    [BigInt.asUintN(64, -4096n), 1n], // -4096 + 4096 == 0 -> C=1, Z=1 -> HI is false!
    [BigInt.asUintN(64, -4095n), 2n], // -4095 + 4096 == 1 -> C=1, Z=0 -> HI is true!
    [BigInt.asUintN(64, -1n), 2n],    // -1 + 4096 == 4095 -> C=1, Z=0 -> HI is true!
  ];
  for (const [x0Val, expX1] of cmnCases) {
    const rCmn = runWasm(path.join(outDir, 'fexir_arm64_cmn_bhi.wasm'), (dv, base) => {
      setGpr(dv, base, 0, x0Val);
    });
    assert.equal(rCmn.exitReason, 1n);
    assert.equal(getGpr(rCmn.dv, rCmn.statePtr, 1), expX1, `cmn x0=0x${x0Val.toString(16)} -> x1`);
  }

  const rSubs = runWasm(path.join(outDir, 'fexir_arm64_subs_loop.wasm'), (dv, base) => {
    setGpr(dv, base, 4, 10n);
  });
  assert.equal(rSubs.exitReason, 1n);
  assert.equal(getGpr(rSubs.dv, rSubs.statePtr, 0), 0n);
  assert.equal(getGpr(rSubs.dv, rSubs.statePtr, 4), 0n);
  console.log('[V8 PASS] ARM64 deferred OP_ADDNZCV (cmn; b.hi) + live-result OP_ADDWITHFLAGS loop');
}

// 42. Exact Temp-GPR Liveness & Local-Copy Elimination (ExtGPR x19 = ExtGPR[3])
{
  const getExtGpr = (dv, base, idx) => dv.getBigUint64(base + 1264 + idx * 8, true);
  const setExtGpr = (dv, base, idx, v) => dv.setBigUint64(base + 1264 + idx * 8, BigInt.asUintN(64, v), true);

  const rFnv = runWasm(path.join(outDir, 'fexir_arm64_extgpr_fnv.wasm'), (dv, base) => {
    setExtGpr(dv, base, 3, 0xcbf29ce484222325n); // x19
    setGpr(dv, base, 0, 0x41n);                 // x0
    setGpr(dv, base, 1, 0x100000001b3n);        // x1
    setGpr(dv, base, 2, 5n);                    // x2
  });
  assert.equal(rFnv.exitReason, 1n);
  let exp = 0xcbf29ce484222325n;
  for (let i = 0; i < 5; i++) {
    exp = BigInt.asUintN(64, (exp ^ 0x41n) * 0x100000001b3n);
  }
  assert.equal(getExtGpr(rFnv.dv, rFnv.statePtr, 3), exp);

  const rSelfXor = runWasm(path.join(outDir, 'fexir_arm64_extgpr_selfxor.wasm'), (dv, base) => {
    setExtGpr(dv, base, 3, 0x12345678n);
  });
  assert.equal(rSelfXor.exitReason, 1n);
  assert.equal(getExtGpr(rSelfXor.dv, rSelfXor.statePtr, 3), 7n);

  const rLdrSelf = runWasm(path.join(outDir, 'fexir_arm64_extgpr_ldrself.wasm'), (dv, base) => {
    const ptr = 0x22000n;
    setExtGpr(dv, base, 3, ptr);
    dv.setBigUint64(Number(ptr), 99n, true);
  });
  assert.equal(rLdrSelf.exitReason, 1n);
  assert.equal(getExtGpr(rLdrSelf.dv, rLdrSelf.statePtr, 3), 100n);

  const rCross0 = runWasm(path.join(outDir, 'fexir_arm64_extgpr_crossblk.wasm'), (dv, base) => {
    setExtGpr(dv, base, 3, 10n);
    setGpr(dv, base, 2, 0n);
  });
  assert.equal(rCross0.exitReason, 1n);
  assert.equal(getExtGpr(rCross0.dv, rCross0.statePtr, 3), 20n);

  const rCross1 = runWasm(path.join(outDir, 'fexir_arm64_extgpr_crossblk.wasm'), (dv, base) => {
    setExtGpr(dv, base, 3, 10n);
    setGpr(dv, base, 2, 1n);
  });
  assert.equal(rCross1.exitReason, 1n);
  assert.equal(getExtGpr(rCross1.dv, rCross1.statePtr, 3), 18n);
  console.log('[V8 PASS] ARM64 ExtGPR liveness & local-copy elimination');

  // Section 44: OP_ANDWITHFLAGS deferred across CondJump with dead NZCV/PF
  const rAndTaken = runWasm(path.join(outDir, 'fexir_x86_andwithflags_deadnzcv.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x181000n, true);
    setGpr(dv, base, 0, 0xf0n); // RAX
    setGpr(dv, base, 7, 0x0fn); // RDI
  });
  assert.equal(rAndTaken.exitReason, 1n);
  assert.equal(getGpr(rAndTaken.dv, rAndTaken.statePtr, 0), 0n);

  const rAndFall = runWasm(path.join(outDir, 'fexir_x86_andwithflags_deadnzcv.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x181000n, true);
    setGpr(dv, base, 0, 0x3fn); // RAX
    setGpr(dv, base, 7, 0x0fn); // RDI
  });
  assert.equal(rAndFall.exitReason, 1n);
  assert.equal(getGpr(rAndFall.dv, rAndFall.statePtr, 0), 0x10n);
  console.log('[V8 PASS] X86_64 OP_ANDWITHFLAGS deferred with dead NZCV');

  // Section 45: Canonical 0/1 and mask/0 from OP_SELECT / OP_NZCVSELECT
  const rSelNonZero = runWasm(path.join(outDir, 'fexir_x86_select_canon.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x182000n, true);
    setGpr(dv, base, 7, 0x55n); // RDI
    setGpr(dv, base, 6, 0x55n); // RSI
  });
  assert.equal(rSelNonZero.exitReason, 1n);
  assert.equal(getGpr(rSelNonZero.dv, rSelNonZero.statePtr, 0), 1n);          // RAX
  assert.equal(getGpr(rSelNonZero.dv, rSelNonZero.statePtr, 2), 0xffffffffn); // RDX
  assert.equal(getGpr(rSelNonZero.dv, rSelNonZero.statePtr, 3), 1n);          // RBX

  const rSelZero = runWasm(path.join(outDir, 'fexir_x86_select_canon.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x182000n, true);
    setGpr(dv, base, 7, 0n); // RDI
    setGpr(dv, base, 6, 0n); // RSI
  });
  assert.equal(rSelZero.exitReason, 1n);
  assert.equal(getGpr(rSelZero.dv, rSelZero.statePtr, 0), 0n);
  assert.equal(getGpr(rSelZero.dv, rSelZero.statePtr, 2), 0n);
  assert.equal(getGpr(rSelZero.dv, rSelZero.statePtr, 3), 0n);
  console.log('[V8 PASS] X86_64 canonical select/nzcvselect 0/1 & mask/0');

  // Section 46: FusedNZCVSelects OP_POP clobber & LiveAfterGpr
  const rFusedPop = runWasm(path.join(outDir, 'fexir_x86_fused_pop.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x183000n, true);
    const rsp = 0x20000n;
    dv.setBigUint64(Number(rsp), 1n, true); // popped into RCX (1 <= 5)
    setGpr(dv, base, 4, rsp); // RSP
    setGpr(dv, base, 1, 10n); // RCX (10 > 5)
    setGpr(dv, base, 6, 5n);  // RSI
    setGpr(dv, base, 7, 10n); // RDI (10 > 5)
  });
  assert.equal(rFusedPop.exitReason, 1n);
  assert.equal(getGpr(rFusedPop.dv, rFusedPop.statePtr, 8), 1n);  // R8 (from pop-interrupted setg)
  assert.equal(getGpr(rFusedPop.dv, rFusedPop.statePtr, 0), 10n); // RAX
  assert.equal(getGpr(rFusedPop.dv, rFusedPop.statePtr, 2), 1n);  // RDX (LiveAfterGpr)
  console.log('[V8 PASS] X86_64 FusedNZCVSelects OP_POP clobber & LiveAfterGpr');

  // Section 47: Folded OP_SUBNZCV MI/PL branch with inverted layout
  const rJsNeg = runWasm(path.join(outDir, 'fexir_x86_sign_js.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x184000n, true);
    setGpr(dv, base, 7, 0n); // RDI
    setGpr(dv, base, 6, 1n); // RSI (0 - 1 = -1 -> SF=1 -> js taken -> 11)
  });
  assert.equal(rJsNeg.exitReason, 1n);
  assert.equal(getGpr(rJsNeg.dv, rJsNeg.statePtr, 0), 11n);

  const rJsPos = runWasm(path.join(outDir, 'fexir_x86_sign_js.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x184000n, true);
    setGpr(dv, base, 7, 2n); // RDI
    setGpr(dv, base, 6, 1n); // RSI (2 - 1 = 1 -> SF=0 -> js not taken -> 22)
  });
  assert.equal(rJsPos.exitReason, 1n);
  assert.equal(getGpr(rJsPos.dv, rJsPos.statePtr, 0), 22n);

  const rJnsNeg = runWasm(path.join(outDir, 'fexir_x86_sign_jns.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x185000n, true);
    setGpr(dv, base, 7, 0n);
    setGpr(dv, base, 6, 1n); // SF=1 -> jns not taken -> 22
  });
  assert.equal(rJnsNeg.exitReason, 1n);
  assert.equal(getGpr(rJnsNeg.dv, rJnsNeg.statePtr, 0), 22n);

  const rJnsPos = runWasm(path.join(outDir, 'fexir_x86_sign_jns.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x185000n, true);
    setGpr(dv, base, 7, 2n);
    setGpr(dv, base, 6, 1n); // SF=0 -> jns taken -> 11
  });
  assert.equal(rJnsPos.exitReason, 1n);
  assert.equal(getGpr(rJnsPos.dv, rJnsPos.statePtr, 0), 11n);
  console.log('[V8 PASS] X86_64 folded OP_SUBNZCV MI/PL branch');

  // Section 49: Arm64 scalar-SIMD SCVTF/UCVTF and vector UCVTF
  const rArm64Cvt = runWasm(path.join(outDir, 'fexir_arm64_scvtf_ucvtf.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x187000n, true);
    // V0 = 0xFFFFFFFF_FFFFFFF6 (-10 as i32, 18446744073709551606 as u64)
    dv.setBigUint64(base + OFFSETS.xmm + 0 * 16, 0xFFFFFFFFFFFFFFF6n, true);
    // V3 = [0, 1, 0x7FFFFFFF, 0xFFFFFFFF]
    dv.setUint32(base + OFFSETS.xmm + 3 * 16 + 0, 0, true);
    dv.setUint32(base + OFFSETS.xmm + 3 * 16 + 4, 1, true);
    dv.setUint32(base + OFFSETS.xmm + 3 * 16 + 8, 0x7FFFFFFF, true);
    dv.setUint32(base + OFFSETS.xmm + 3 * 16 + 12, 0xFFFFFFFF, true);
  });
  assert.equal(rArm64Cvt.exitReason, 0n);
  assert.equal(rArm64Cvt.dv.getFloat32(rArm64Cvt.statePtr + OFFSETS.xmm + 1 * 16, true), -10.0);
  assert.equal(rArm64Cvt.dv.getFloat64(rArm64Cvt.statePtr + OFFSETS.xmm + 2 * 16, true), 18446744073709551616.0);
  assert.equal(rArm64Cvt.dv.getFloat32(rArm64Cvt.statePtr + OFFSETS.xmm + 3 * 16 + 0, true), 0.0);
  assert.equal(rArm64Cvt.dv.getFloat32(rArm64Cvt.statePtr + OFFSETS.xmm + 3 * 16 + 4, true), 1.0);
  assert.equal(rArm64Cvt.dv.getFloat32(rArm64Cvt.statePtr + OFFSETS.xmm + 3 * 16 + 8, true), 2147483648.0);
  assert.equal(rArm64Cvt.dv.getFloat32(rArm64Cvt.statePtr + OFFSETS.xmm + 3 * 16 + 12, true), 4294967296.0);
  console.log('[V8 PASS] ARM64 scalar-SIMD SCVTF/UCVTF + vector UCVTF');

  // Section 50: X86_64 coalesced movntdq run with intermediate LEA across 4 KiB page boundary
  const ntBase = 0x10000;
  const ntAddr = ntBase + 0xFF0; // 16B-aligned (NOT 32B-aligned), crosses 4 KiB boundary at +0x10
  const rNt = runWasm(path.join(outDir, 'fexir_x86_movntdq_pagecross.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x188000n, true);
    setGpr(dv, base, 7, BigInt(ntAddr)); // RDI
    setGpr(dv, base, 1, 1n);             // RCX = 1 iteration
    dv.setBigUint64(base + OFFSETS.xmm + 0 * 16 + 0, 0x0123456789ABCDEFn, true);
    dv.setBigUint64(base + OFFSETS.xmm + 0 * 16 + 8, 0xFEDCBA9876543210n, true);
    dv.setBigUint64(base + OFFSETS.xmm + 1 * 16 + 0, 0x1122334455667788n, true);
    dv.setBigUint64(base + OFFSETS.xmm + 1 * 16 + 8, 0x99AABBCCDDEEFF00n, true);
  });
  assert.equal(rNt.exitReason, 0n);
  assert.equal(rNt.dv.getBigUint64(ntAddr + 0, true), 0x0123456789ABCDEFn);
  assert.equal(rNt.dv.getBigUint64(ntAddr + 8, true), 0xFEDCBA9876543210n);
  assert.equal(rNt.dv.getBigUint64(ntAddr + 16, true), 0x1122334455667788n);
  assert.equal(rNt.dv.getBigUint64(ntAddr + 24, true), 0x99AABBCCDDEEFF00n);
  assert.equal(getGpr(rNt.dv, rNt.statePtr, 0), BigInt(ntAddr + 16)); // RAX from intermediate LEA
  console.log('[V8 PASS] X86_64 movntdq coalesced run + intermediate LEA page-cross');

  // Section 51: X86_64 MXCSR=0x9FC0 (FTZ+DAZ) addps/addss compile & execution check.
  // Note: GuestIRCompiler sets NativeFloatMath=true (bypassing MXCSR checks), while live
  // Wasm64JITCore::EmitJITCode keeps NativeFloatMath=false on x86_64 so threads with
  // MXCSR=0x9FC0 hit the bit-exact inline FTZ/DAZ SIMD fast path instead of SoftFloat.
  const mxcsrMatch = stdout.match(/mxcsr=(\d+)/);
  assert.ok(mxcsrMatch, 'missing mxcsr offset in OFFSETS');
  const mxcsrOff = Number(mxcsrMatch[1]);
  const rFtzV = runWasm(path.join(outDir, 'fexir_x86_ftz_addps.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x189000n, true);
    dv.setUint32(base + mxcsrOff, 0x9FC0, true);
    dv.setFloat32(base + OFFSETS.xmm + 0 * 16 + 0, 1.0, true);
    dv.setFloat32(base + OFFSETS.xmm + 0 * 16 + 4, -2.0, true);
    dv.setFloat32(base + OFFSETS.xmm + 0 * 16 + 8, 1.5, true);
    dv.setUint32(base + OFFSETS.xmm + 0 * 16 + 12, 0x7FC00001, true); // quiet NaN
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 0, 0.5, true);
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 4, -0.25, true);
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 8, 2.25, true);
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 12, 1.0, true);
  });
  assert.equal(rFtzV.exitReason, 0n);
  assert.equal(rFtzV.dv.getFloat32(rFtzV.statePtr + OFFSETS.xmm + 0, true), 1.5);
  assert.equal(rFtzV.dv.getFloat32(rFtzV.statePtr + OFFSETS.xmm + 4, true), -2.25);
  assert.equal(rFtzV.dv.getFloat32(rFtzV.statePtr + OFFSETS.xmm + 8, true), 3.75);
  assert.equal(Number.isNaN(rFtzV.dv.getFloat32(rFtzV.statePtr + OFFSETS.xmm + 12, true)), true);

  const rFtzS = runWasm(path.join(outDir, 'fexir_x86_ftz_addss.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x18A000n, true);
    dv.setUint32(base + mxcsrOff, 0x9FC0, true);
    dv.setFloat32(base + OFFSETS.xmm + 0 * 16 + 0, 1.5, true);
    dv.setUint32(base + OFFSETS.xmm + 0 * 16 + 4, 0x00000005, true);
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 0, 2.25, true);
  });
  assert.equal(rFtzS.exitReason, 0n);
  assert.equal(rFtzS.dv.getFloat32(rFtzS.statePtr + OFFSETS.xmm + 0, true), 3.75);
  assert.equal(rFtzS.dv.getUint32(rFtzS.statePtr + OFFSETS.xmm + 4, true), 0x00000005); // lane 1 preserved!
  console.log('[V8 PASS] X86_64 MXCSR=0x9FC0 FTZ/DAZ addps/addss');

  // Section 52: X86_64 MXCSR=0x9FC0 (FTZ+DAZ) sqrtps/sqrtss compile & execution check.
  const rSqrtV = runWasm(path.join(outDir, 'fexir_x86_ftz_sqrtps.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x18B000n, true);
    dv.setUint32(base + mxcsrOff, 0x9FC0, true);
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 0, 4.0, true);
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 4, 9.0, true);
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 8, 16.0, true);
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 12, 25.0, true);
  });
  assert.equal(rSqrtV.exitReason, 0n);
  assert.equal(rSqrtV.dv.getFloat32(rSqrtV.statePtr + OFFSETS.xmm + 0, true), 2.0);
  assert.equal(rSqrtV.dv.getFloat32(rSqrtV.statePtr + OFFSETS.xmm + 4, true), 3.0);
  assert.equal(rSqrtV.dv.getFloat32(rSqrtV.statePtr + OFFSETS.xmm + 8, true), 4.0);
  assert.equal(rSqrtV.dv.getFloat32(rSqrtV.statePtr + OFFSETS.xmm + 12, true), 5.0);

  const rSqrtS = runWasm(path.join(outDir, 'fexir_x86_ftz_sqrtss.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x18C000n, true);
    dv.setUint32(base + mxcsrOff, 0x9FC0, true);
    dv.setUint32(base + OFFSETS.xmm + 0 * 16 + 4, 0x00000007, true);
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 0, 49.0, true);
  });
  assert.equal(rSqrtS.exitReason, 0n);
  assert.equal(rSqrtS.dv.getFloat32(rSqrtS.statePtr + OFFSETS.xmm + 0, true), 7.0);
  assert.equal(rSqrtS.dv.getUint32(rSqrtS.statePtr + OFFSETS.xmm + 4, true), 0x00000007); // lane 1 preserved!
  console.log('[V8 PASS] X86_64 MXCSR=0x9FC0 FTZ/DAZ sqrtps/sqrtss');

  // Section 53: X86_64 MXCSR=0x9FC0 cvtdq2ps/cvttps2dq round-trip check.
  const rCvtDq = runWasm(path.join(outDir, 'fexir_x86_ftz_cvtdq.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x18D000n, true);
    dv.setUint32(base + mxcsrOff, 0x9FC0, true);
    dv.setInt32(base + OFFSETS.xmm + 1 * 16 + 0, -42, true);
    dv.setInt32(base + OFFSETS.xmm + 1 * 16 + 4, 0, true);
    dv.setInt32(base + OFFSETS.xmm + 1 * 16 + 8, 1234, true);
    dv.setInt32(base + OFFSETS.xmm + 1 * 16 + 12, 7, true);
  });
  assert.equal(rCvtDq.exitReason, 0n);
  assert.equal(rCvtDq.dv.getFloat32(rCvtDq.statePtr + OFFSETS.xmm + 0 * 16 + 0, true), -42.0);
  assert.equal(rCvtDq.dv.getFloat32(rCvtDq.statePtr + OFFSETS.xmm + 0 * 16 + 4, true), 0.0);
  assert.equal(rCvtDq.dv.getFloat32(rCvtDq.statePtr + OFFSETS.xmm + 0 * 16 + 8, true), 1234.0);
  assert.equal(rCvtDq.dv.getFloat32(rCvtDq.statePtr + OFFSETS.xmm + 0 * 16 + 12, true), 7.0);
  assert.equal(rCvtDq.dv.getInt32(rCvtDq.statePtr + OFFSETS.xmm + 2 * 16 + 0, true), -42);
  assert.equal(rCvtDq.dv.getInt32(rCvtDq.statePtr + OFFSETS.xmm + 2 * 16 + 4, true), 0);
  assert.equal(rCvtDq.dv.getInt32(rCvtDq.statePtr + OFFSETS.xmm + 2 * 16 + 8, true), 1234);
  assert.equal(rCvtDq.dv.getInt32(rCvtDq.statePtr + OFFSETS.xmm + 2 * 16 + 12, true), 7);
  console.log('[V8 PASS] X86_64 MXCSR=0x9FC0 cvtdq2ps/cvttps2dq');

  // Section 54: X86_64 MXCSR=0x9FC0 roundps (ceil).
  const rRound = runWasm(path.join(outDir, 'fexir_x86_ftz_roundps.wasm'), (dv, base) => {
    dv.setBigUint64(base + OFFSETS.rip, 0x18E100n, true);
    dv.setUint32(base + mxcsrOff, 0x9FC0, true);
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 0, 1.25, true);
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 4, -1.25, true);
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 8, 3.0, true);
    dv.setFloat32(base + OFFSETS.xmm + 1 * 16 + 12, -0.5, true);
  });
  assert.equal(rRound.exitReason, 0n);
  assert.equal(rRound.dv.getFloat32(rRound.statePtr + OFFSETS.xmm + 0 * 16 + 0, true), 2.0);
  assert.equal(rRound.dv.getFloat32(rRound.statePtr + OFFSETS.xmm + 0 * 16 + 4, true), -1.0);
  assert.equal(rRound.dv.getFloat32(rRound.statePtr + OFFSETS.xmm + 0 * 16 + 8, true), 3.0);
  assert.equal(Object.is(rRound.dv.getFloat32(rRound.statePtr + OFFSETS.xmm + 0 * 16 + 12, true), -0.0), true);
  console.log('[V8 PASS] X86_64 MXCSR=0x9FC0 roundps');
}

// Section 55: X86_64 VFMADD213PS/VFMADD213PD unmasked OE/UE exact vs inexact PE & cross-lane MXCSR.
{
  const wasmIrProbe = process.env.WAFEX_WASM_IR_PROBE || path.join(rootDir, 'build-fex-ir', 'Bin', 'WasmIRProbe');
  const runElf = path.join(rootDir, 'test', 'run-elf.mjs');
  if (fs.existsSync(wasmIrProbe)) {
    const fmaDir = fs.mkdtempSync(path.join(os.tmpdir(), 'wafex-fma-mxcsr-'));
    try {
      const cases = [
        {
          name: 'vfmadd213ps_oe_inexact',
          insn: 'vfmadd213ps %xmm2, %xmm1, %xmm0',
          v0: '.long 0x7f000000, 0x3f800000, 0x3f800000, 0x3f800000',
          v1: '.long 0x40000000, 0x3f800000, 0x3f800000, 0x3f800000',
          v2: '.long 0x3f800000, 0x00000000, 0x00000000, 0x00000000',
          mxcsr: 0x1b80, code: 4, expectMxcsr: 0x1ba8,
        },
        {
          name: 'vfmadd213ps_oe_exact',
          insn: 'vfmadd213ps %xmm2, %xmm1, %xmm0',
          v0: '.long 0x7f000000, 0x3f800000, 0x3f800000, 0x3f800000',
          v1: '.long 0x40000000, 0x3f800000, 0x3f800000, 0x3f800000',
          v2: '.long 0x00000000, 0x00000000, 0x00000000, 0x00000000',
          mxcsr: 0x1b80, code: 4, expectMxcsr: 0x1b88,
        },
        {
          name: 'vfmadd213ps_cross_ue_pe',
          insn: 'vfmadd213ps %xmm2, %xmm1, %xmm0',
          v0: '.long 0x00800000, 0x3f800000, 0x3f800000, 0x3f800000',
          v1: '.long 0x3f000000, 0x3f800000, 0x3f800000, 0x3f800000',
          v2: '.long 0x00000000, 0x33800000, 0x00000000, 0x00000000',
          mxcsr: 0x1780, code: 5, expectMxcsr: 0x17b0,
        },
        {
          name: 'vfmadd213pd_oe_inexact',
          insn: 'vfmadd213pd %xmm2, %xmm1, %xmm0',
          v0: '.quad 0x7fe0000000000000, 0x3ff0000000000000',
          v1: '.quad 0x4000000000000000, 0x3ff0000000000000',
          v2: '.quad 0x3ff0000000000000, 0x0000000000000000',
          mxcsr: 0x1b80, code: 4, expectMxcsr: 0x1ba8,
        },
        {
          name: 'vfmadd213pd_oe_exact',
          insn: 'vfmadd213pd %xmm2, %xmm1, %xmm0',
          v0: '.quad 0x7fe0000000000000, 0x3ff0000000000000',
          v1: '.quad 0x4000000000000000, 0x3ff0000000000000',
          v2: '.quad 0x0000000000000000, 0x0000000000000000',
          mxcsr: 0x1b80, code: 4, expectMxcsr: 0x1b88,
        },
        {
          name: 'vfmadd213pd_ue_inexact',
          insn: 'vfmadd213pd %xmm2, %xmm1, %xmm0',
          v0: '.quad 0x0df0000000000001, 0x3ff0000000000000',
          v1: '.quad 0x3200000000000001, 0x3ff0000000000000',
          v2: '.quad 0x0000000000000000, 0x0000000000000000',
          mxcsr: 0x1780, code: 5, expectMxcsr: 0x17b0,
        },
        {
          name: 'vfmadd213pd_ue_exact',
          insn: 'vfmadd213pd %xmm2, %xmm1, %xmm0',
          v0: '.quad 0x0df0000000000000, 0x3ff0000000000000',
          v1: '.quad 0x3200000000000000, 0x3ff0000000000000',
          v2: '.quad 0x0000000000000000, 0x0000000000000000',
          mxcsr: 0x1780, code: 5, expectMxcsr: 0x1790,
        },
        {
          name: 'vfmadd213ps_unmasked_ie',
          insn: 'vfmadd213ps %xmm2, %xmm1, %xmm0',
          v0: '.long 0x00000000, 0x7f000000, 0x3f800000, 0x3f800000',
          v1: '.long 0x7f800000, 0x40000000, 0x3f800000, 0x3f800000',
          v2: '.long 0x00000000, 0x3f800000, 0x00000000, 0x00000000',
          mxcsr: 0x1f00, code: 7, expectMxcsr: 0x1f01,
        },
      ];
      for (const tc of cases) {
        const asmPath = path.join(fmaDir, `${tc.name}.S`);
        const elfPath = path.join(fmaDir, tc.name);
        fs.writeFileSync(asmPath, `.section .rodata
.balign 16
mxcsr_in: .long 0x${tc.mxcsr.toString(16)}
.balign 16
vec0: ${tc.v0}
.balign 16
vec1: ${tc.v1}
.balign 16
vec2: ${tc.v2}
.section .text
.global _start
.type _start,@function
_start:
  ldmxcsr mxcsr_in(%rip)
  movdqa vec0(%rip), %xmm0
  movdqa vec1(%rip), %xmm1
  movdqa vec2(%rip), %xmm2
.global fault_insn
fault_insn:
  ${tc.insn}
  mov $1, %edi
  mov $60, %eax
  syscall
.section .note.GNU-stack,"",@progbits
`);
        execFileSync('clang', [
          '--target=x86_64-unknown-linux-gnu', '-mavx', '-mfma',
          '-nostdlib', '-static', '-Wl,--build-id=none', asmPath, '-o', elfPath,
        ]);
        const nmOut = execFileSync('nm', [elfPath], { encoding: 'utf8' });
        const match = nmOut.match(/^([0-9a-fA-F]+)\s+\S+\s+fault_insn$/m);
        assert.ok(match, `${tc.name}: fault_insn symbol missing`);
        execFileSync(process.execPath, [
          runElf, wasmIrProbe, elfPath,
          `--expect-fault=8,19,${tc.code},0x${match[1]}`,
          `--expect-fault-mxcsr=0x${tc.expectMxcsr.toString(16)}`,
        ], { stdio: 'pipe' });
      }
      console.log('[V8 PASS] X86_64 VFMADD213PS/VFMADD213PD unmasked OE/UE/IE MXCSR');
    } finally {
      fs.rmSync(fmaDir, { recursive: true, force: true });
    }
  }
}
