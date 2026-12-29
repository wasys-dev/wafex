// SPDX-License-Identifier: MIT
// Usage: node test/cir-wasm/run-flags.mjs TRIAL-COMPILER.wasm INTERPRETER.wasm
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../../runtime/snapshot-compiler.mjs';

const [trialPath, interpreterPath] = process.argv.slice(2);
if (!trialPath || !interpreterPath || process.argv.length !== 4) {
  throw new Error('usage: node test/cir-wasm/run-flags.mjs TRIAL-COMPILER.wasm INTERPRETER.wasm');
}

const MASK_FLAGS = 0x8d5n; // CF, PF, AF, ZF, SF, OF
const FLAG_CF = 1n << 0n;
const FLAG_PF = 1n << 2n;
const FLAG_AF = 1n << 4n;
const FLAG_ZF = 1n << 6n;
const FLAG_SF = 1n << 7n;
const FLAG_OF = 1n << 11n;
const SHL_DEFINED = FLAG_CF | FLAG_PF | FLAG_ZF | FLAG_SF | FLAG_OF;
const INITIAL_FLAGS = MASK_FLAGS;
const RETURN_RIP = 0x400100n;
const STACK_TOP = 0x701000n;
const CASES = [
  {name:'add', pc:0x400000n, hex:'4889d84801c8c3', insns:3,
    rbx:0xfn, rcx:1n, rdi:0n, rsi:0n, rax:0x10n,
    checkMask:MASK_FLAGS, expectedFlags:FLAG_AF},
  {name:'lea', pc:0x400040n, hex:'488d44b708c3', insns:2,
    rbx:0n, rcx:0n, rdi:0x1000n, rsi:0x20n, rax:0x1088n,
    checkMask:MASK_FLAGS, expectedFlags:INITIAL_FLAGS},
  {name:'shl', pc:0x400080n, hex:'4889d848d3e0c3', insns:3,
    rbx:0x55n, rdi:0n, rsi:0n, cl:0, rax:0x55n,
    checkMask:MASK_FLAGS, expectedFlags:INITIAL_FLAGS},
  {name:'shl', pc:0x400080n, hex:'4889d848d3e0c3', insns:3,
    rbx:0x55n, rdi:0n, rsi:0n, cl:1, rax:0xaan,
    checkMask:SHL_DEFINED, expectedFlags:FLAG_PF},
  {name:'shl', pc:0x400080n, hex:'4889d848d3e0c3', insns:3,
    rbx:0x55n, rdi:0n, rsi:0n, cl:64, rax:0x55n,
    checkMask:MASK_FLAGS, expectedFlags:INITIAL_FLAGS},
];

function asHex(hex) { return Uint8Array.from(Buffer.from(hex, 'hex')); }
function equal(actual, expected, label) {
  assert.equal(actual, expected, `${label}: got 0x${BigInt(actual).toString(16)}, expected 0x${BigInt(expected).toString(16)}`);
}

const trialModule = new WebAssembly.Module(readFileSync(trialPath));
assert(WebAssembly.Module.exports(trialModule).some(e => e.name === 'WafexTryColdSnapshot'),
  'compiler is missing WafexTryColdSnapshot');
const compiler = createSnapshotCompiler(trialModule, {
  dispatch:true, memoryProvider:'external', externalProfile:'general', mem32Table32:true,
});
const interpreterModule = new WebAssembly.Module(readFileSync(interpreterPath));
const interpreter = new WebAssembly.Instance(interpreterModule, {}).exports;
assert(interpreter.memory instanceof WebAssembly.Memory, 'interpreter must export memory');
for (const name of ['cir_blob_ptr','cir_blob_capacity','cir_run_flags','cir_status','cir_completed_insns',
  'cir_next_rip','cir_taken','cir_committed_store','cir_frame_unchanged','cir_rax','cir_rsp','cir_rip',
  'cir_rflags_arch','cir_raw_nzcv','cir_raw_pf','cir_raw_af','cir_mem_reads','cir_mem_probes','cir_mem_writes']) {
  assert.equal(typeof interpreter[name], 'function', `flags runner is missing ${name}`);
}
const blobPtr = interpreter.cir_blob_ptr();
const blobCapacity = interpreter.cir_blob_capacity();
const compiledByCode = new Map();

function compileRealColdIr(item) {
  const key = `${item.pc}:${item.hex}`;
  let compiled = compiledByCode.get(key);
  if (compiled) return compiled;
  const blob = asHex(item.hex);
  const output = compiler.compile(item.pc, blob, 8, 8192, {coldTrial:true});
  assert(output.coldIR && !output.block, `${item.name}: compiler did not return cold CIR`);
  assert.equal(output.telemetry.postRA, true, `${item.name}: expected compiler-produced post-RA CIR`);
  assert.equal(output.telemetry.decoded, item.insns, `${item.name}: compiler-decoded instruction count`);
  compiled = {blob:output.coldIR, telemetry:output.telemetry};
  compiledByCode.set(key, compiled);
  return compiled;
}

function verify(item, compiled) {
  assert(compiled.blob.byteLength <= blobCapacity, `${item.name}: CIR exceeds runner buffer`);
  new Uint8Array(interpreter.memory.buffer, blobPtr, compiled.blob.byteLength).set(compiled.blob);
  const rcx = item.name === 'shl' ? BigInt(item.cl) : (item.rcx ?? 0n);
  const result = interpreter.cir_run_flags(compiled.blob.byteLength, item.pc, item.insns,
    item.rbx, rcx, item.rdi, item.rsi, RETURN_RIP, INITIAL_FLAGS);
  const label = `${item.name}${item.cl === undefined ? '' : ` CL=${item.cl}`}`;
  equal(result, 0, `${label} status`);
  equal(interpreter.cir_status(), 0, `${label} result status`);
  equal(interpreter.cir_completed_insns(), item.insns, `${label} completed instructions`);
  equal(interpreter.cir_next_rip(), RETURN_RIP, `${label} next RIP`);
  equal(interpreter.cir_rip(), RETURN_RIP, `${label} committed RIP`);
  equal(interpreter.cir_rax(), item.rax, `${label} RAX`);
  equal(interpreter.cir_rsp(), STACK_TOP, `${label} RSP after RET`);
  equal(interpreter.cir_taken(), 1, `${label} RET taken`);
  equal(interpreter.cir_committed_store(), 0, `${label} stores`);
  equal(interpreter.cir_frame_unchanged(), 0, `${label} frame committed`);
  equal(interpreter.cir_mem_reads(), 1, `${label} RET stack reads`);
  equal(interpreter.cir_mem_probes(), 0, `${label} write probes`);
  equal(interpreter.cir_mem_writes(), 0, `${label} writes`);

  const archFlags = BigInt(interpreter.cir_rflags_arch()) & MASK_FLAGS;
  const raw = {nzcv:interpreter.cir_raw_nzcv(), pf:interpreter.cir_raw_pf(), af:interpreter.cir_raw_af()};
  console.log('CIR_FLAGS_RAW', JSON.stringify({name:item.name, cl:item.cl ?? null,
    arch:`0x${archFlags.toString(16)}`, raw}));
  equal(archFlags & item.checkMask, item.expectedFlags & item.checkMask, `${label} defined RFLAGS`);

  return {name:item.name, cl:item.cl ?? null, insns:item.insns,
    rax:`0x${BigInt(interpreter.cir_rax()).toString(16)}`,
    flags:`0x${archFlags.toString(16)}`, raw};
}

try {
  const outputs = CASES.map(item => verify(item, compileRealColdIr(item)));
  // MOVQ xmm1,rbx ; PSHUFD xmm0,xmm1,81h ; MOVQ rax,xmm0 ; RET.
  // The first two dword indices are 1 and 0. The upper lanes select 0 and 2.
  const shuffle = {name:'pshufd', pc:0x400200n, hex:'66480f6ecb660f70c18166480f7ec0c3',
    insns:4, rbx:0x0123456712345678n, rcx:0n, rdi:0n, rsi:0n, rax:0x1234567801234567n,
    checkMask:MASK_FLAGS, expectedFlags:INITIAL_FLAGS};
  assert.equal(compiler.preRAColdControl(1,1n),1n);
  const rejected=compiler.preRAColdStats(1);
  const shuffled=compiler.compile(shuffle.pc,asHex(shuffle.hex),8,8192,{coldTrial:true,tailChaining:true});
  assert(shuffled.coldIR && !shuffled.block, 'expected Pre-RA PSHUFD, got '+shuffled.rejectOpName);
  assert.equal(compiler.preRAColdStats(1),rejected,'PSHUFD fell through to Post-RA');
  assert.equal(shuffled.telemetry.decoded,shuffle.insns);
  console.log('PRE_SHUFFLE_OK',JSON.stringify(verify(shuffle,{blob:shuffled.coldIR})));
  console.log('CIR_FLAGS_OK', JSON.stringify({initialFlags:`0x${INITIAL_FLAGS.toString(16)}`,
    tested:outputs, note:'SHL CL=1 checks only CF, PF, ZF, SF, OF; AF is architecturally undefined for nonzero shifts.'}));
} finally {
  compiler.close();
}
