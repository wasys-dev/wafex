// SPDX-License-Identifier: MIT
// Usage: node test/cir-wasm/bench.mjs EXPERIMENTAL.wasm ORIGINAL.wasm INTERPRETER.wasm [--rounds N] [--steady N]
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../../runtime/snapshot-compiler.mjs';
import {instantiateMemoryBlock} from '../../runtime/snapshot-block.mjs';

const usage = 'usage: node test/cir-wasm/bench.mjs EXPERIMENTAL.wasm ORIGINAL.wasm INTERPRETER.wasm [--rounds N] [--steady N]';
const argv = process.argv.slice(2);
const paths = [];
let rounds = 6;
let steady = 256;
for (let i = 0; i < argv.length; ++i) {
  if (argv[i] === '--rounds' || argv[i] === '--steady') {
    const option = argv[i];
    const value = Number(argv[++i]);
    const maximum = option === '--rounds' ? 12 : 1000;
    if (!Number.isSafeInteger(value) || value <= 0 || value > maximum)
      throw new Error(`${option} must be in 1..${maximum}`);
    if (option === '--rounds') rounds = value;
    else steady = value;
  } else if (argv[i].startsWith('--')) {
    throw new Error(`unknown option: ${argv[i]}\n${usage}`);
  } else {
    paths.push(argv[i]);
  }
}
if (paths.length !== 3) throw new Error(usage);
const [experimentalPath, originalPath, interpreterPath] = paths;
const now = () => process.hrtime.bigint();
const timed = fn => {
  const begin = now();
  const value = fn();
  return {value, ns: Number(now() - begin)};
};
const bytes = path => readFileSync(path);
const asHex = hex => Uint8Array.from(Buffer.from(hex, 'hex'));
const MASK64 = (1n << 64n) - 1n;
const EXPECTED_RAX = item => item.name === 'add' ? 42n
  : item.name === 'lea' ? 0x1088n
  : (0x55n << BigInt(item.cl & 63)) & MASK64;
const CASES = [
  {name:'add', offset:0x00n, hex:'4889d84801c8c3', count:3, inputMask:3, rbx:40n, rcx:2n, rdi:0n, rsi:0n},
  {name:'lea', offset:0x40n, hex:'488d44b708c3', count:2, inputMask:12, rbx:0n, rcx:0n, rdi:0x1000n, rsi:0x20n},
  {name:'shl', offset:0x80n, hex:'4889d848d3e0c3', count:3, inputMask:3, rbx:0x55n, rcx:0n, rdi:0n, rsi:0n, cl:[0,1,64]},
];

const FRAME = 0x1000;
const FRAME_BYTES = 4160;
const OFF_RIP = 24;
const OFF_GPR = 32;
const GPR_RAX = 0;
const GPR_RCX = 1;
const GPR_RBX = 3;
const GPR_RSP = 4;
const GPR_RSI = 6;
const GPR_RDI = 7;
const STACK_BASE = 0x700000;
const STACK_BYTES = 4096;
const STACK_TOP = BigInt(STACK_BASE + STACK_BYTES);
const JIT_PAGES = 128;
const guestMemory = new WebAssembly.Memory({initial:JIT_PAGES, maximum:JIT_PAGES});

function set64(view, address, value) {
  view.setBigUint64(address, BigInt(value) & MASK64, true);
}

function initCompiler(path, options) {
  const wasmBytes = bytes(path);
  const moduleResult = timed(() => new WebAssembly.Module(wasmBytes));
  const compilerResult = timed(() => createSnapshotCompiler(moduleResult.value, options));
  return {
    compiler: compilerResult.value,
    module: moduleResult.value,
    moduleNs: moduleResult.ns,
    instantiateNs: compilerResult.ns,
  };
}

const experimental = initCompiler(experimentalPath, {
  dispatch:true, memoryProvider:'external', externalProfile:'general', mem32Table32:true,
});
const original = initCompiler(originalPath, {
  dispatch:true, memoryProvider:'external', externalProfile:'general', mem32Table32:true,
});
assert(WebAssembly.Module.exports(experimental.module).some(e => e.name === 'WafexTryColdSnapshot'),
  'experimental compiler is missing WafexTryColdSnapshot');
assert(!WebAssembly.Module.exports(original.module).some(e => e.name === 'WafexTryColdSnapshot'),
  'original compiler unexpectedly exports WafexTryColdSnapshot');

const interpreterBytes = bytes(interpreterPath);
const interpreterModuleResult = timed(() => new WebAssembly.Module(interpreterBytes));
const interpreterInstanceResult = timed(() => new WebAssembly.Instance(interpreterModuleResult.value, {}));
const cir = interpreterInstanceResult.value.exports;
assert(cir.memory instanceof WebAssembly.Memory, 'interpreter must export memory');
for (const name of ['cir_blob_ptr','cir_blob_capacity','cir_run','cir_status','cir_completed_insns',
  'cir_next_rip','cir_taken','cir_committed_store','cir_frame_unchanged','cir_rax','cir_rsp','cir_rip',
  'cir_mem_reads','cir_mem_probes','cir_mem_writes']) {
  assert.equal(typeof cir[name], 'function', `interpreter is missing ${name}`);
}
const blobPtr = cir.cir_blob_ptr();
const blobCapacity = cir.cir_blob_capacity();


function itemFor(source, round) {
  const cl = source.name === 'shl' ? source.cl[round % source.cl.length] : undefined;
  return {...source, cl, rcx:source.name === 'shl' ? BigInt(cl) : source.rcx,
    pc:0x400000n + BigInt(round) * 0x1000n + source.offset,
    returnPc:0x400100n + BigInt(round) * 0x1000n + source.offset,
    blob:asHex(source.hex)};
}

function assertCirResult(item, returnedStatus, budget, label) {
  assert.equal(returnedStatus, 0, `${label}: return code`);
  assert.equal(cir.cir_status(), 0, `${label}: status`);
  assert.equal(cir.cir_completed_insns(), item.count, `${label}: executed instruction count`);
  assert.equal(cir.cir_next_rip(), item.returnPc, `${label}: next RIP`);
  assert.equal(cir.cir_rip(), item.returnPc, `${label}: committed RIP`);
  assert.equal(cir.cir_rax(), EXPECTED_RAX(item), `${label}: committed RAX`);
  assert.equal(cir.cir_rsp(), STACK_TOP, `${label}: committed RSP after RET`);
  assert.equal(cir.cir_taken(), 1, `${label}: RET was not taken`);
  assert.equal(cir.cir_committed_store(), 0, `${label}: unexpected guest store`);
  assert.equal(cir.cir_frame_unchanged(), 0, `${label}: frame was not committed`);
  assert.equal(cir.cir_mem_reads(), 1, `${label}: expected one RET stack read`);
  assert.equal(cir.cir_mem_probes(), 0, `${label}: unexpected memory write probe`);
  assert.equal(cir.cir_mem_writes(), 0, `${label}: unexpected memory write`);
  assert.equal(budget, item.count, `${label}: budget mismatch`);
}

function interpreterCall(item) {
  assert(item.blob.byteLength <= blobCapacity, `${item.name}: CIR blob exceeds runner capacity`);
  const prepare = timed(() => new Uint8Array(cir.memory.buffer, blobPtr, item.blob.byteLength).set(item.blob));
  const budget = item.count;
  const result = timed(() => cir.cir_run(item.blob.byteLength, item.pc, budget,
    item.rbx, item.rcx, item.rdi, item.rsi, item.returnPc));
  assertCirResult(item, result.value, budget, `CIR ${item.name} PC=${item.pc.toString(16)}`);
  return {prepareNs:prepare.ns, runNs:result.ns};
}

function interpreterSteadyLean(item) {
  assert(item.blob.byteLength <= blobCapacity, `${item.name}: CIR blob exceeds runner capacity`);
  const blobCopy = timed(() => new Uint8Array(cir.memory.buffer, blobPtr, item.blob.byteLength).set(item.blob));
  const prepare = timed(() => cir.cir_lean_prepare(item.pc, item.rbx, item.rcx, item.rdi, item.rsi,
    item.returnPc, item.inputMask));
  assert.equal(prepare.value, 0, `CIR lean prepare ${item.name} PC=${item.pc.toString(16)}`);
  const batch = timed(() => cir.cir_lean_repeat(steady, item.blob.byteLength, item.count,
    EXPECTED_RAX(item), item.count));
  assert.equal(batch.value, 0, `CIR lean batch ${item.name} PC=${item.pc.toString(16)}`);
  assert.equal(cir.cir_lean_batch_checked(), steady, `CIR lean checked count ${item.name}`);
  assert.equal(cir.cir_lean_batch_failures(), 0, `CIR lean failures ${item.name}`);
  assertCirResult(item, batch.value, item.count, `CIR lean ${item.name} PC=${item.pc.toString(16)}`);
  return {blobCopyNs:blobCopy.ns, prepareNs:prepare.ns, batchNs:batch.ns,
    nsPerExecution:batch.ns / steady, checked:cir.cir_lean_batch_checked()};
}

function interpreterSteady(item) {
  new Uint8Array(cir.memory.buffer, blobPtr, item.blob.byteLength).set(item.blob);
  let status = 0;
  const result = timed(() => {
    for (let i = 0; i < steady; ++i) {
      status = cir.cir_run(item.blob.byteLength, item.pc, item.count,
        item.rbx, item.rcx, item.rdi, item.rsi, item.returnPc);
      if (status !== 0) break;
    }
  });
  assertCirResult(item, status, item.count, `CIR steady ${item.name} PC=${item.pc.toString(16)}`);
  return result.ns / steady;
}

function prepareJit(memory, item) {
  const view = new DataView(memory.buffer);
  new Uint8Array(memory.buffer, FRAME, FRAME_BYTES).fill(0);
  new Uint8Array(memory.buffer, STACK_BASE, STACK_BYTES).fill(0);
  const rsp = STACK_TOP - 8n;
  set64(view, FRAME + OFF_RIP, item.pc);
  view.setUint32(FRAME + 4112, item.count, true);
  set64(view, FRAME + OFF_GPR + GPR_RAX * 8, 0x123456789abcdef0n);
  set64(view, FRAME + OFF_GPR + GPR_RCX * 8, item.rcx);
  set64(view, FRAME + OFF_GPR + GPR_RBX * 8, item.rbx);
  set64(view, FRAME + OFF_GPR + GPR_RSP * 8, rsp);
  set64(view, FRAME + OFF_GPR + GPR_RSI * 8, item.rsi);
  set64(view, FRAME + OFF_GPR + GPR_RDI * 8, item.rdi);
  set64(view, Number(rsp), item.returnPc);
}

function assertJitResult(item, runResult, memory, loadCalls, label) {
  const view = new DataView(memory.buffer);
  assert.equal(runResult, 0n, `${label}: block exit code`);
  assert.equal(view.getBigUint64(FRAME + OFF_RIP, true), item.returnPc, `${label}: committed RIP`);
  assert.equal(view.getBigUint64(FRAME + OFF_GPR + GPR_RAX * 8, true), EXPECTED_RAX(item), `${label}: committed RAX`);
  assert.equal(view.getBigUint64(FRAME + OFF_GPR + GPR_RSP * 8, true), STACK_TOP, `${label}: committed RSP after RET`);
  assert.equal(loadCalls, 1, `${label}: RET must perform one real stack load`);
}

function buildJit(item) {
  const compile = timed(() => original.compiler.compile(item.pc, item.blob, 8, JIT_PAGES));
  assert(compile.value.block instanceof Uint8Array, `JIT ${item.name}: compiler did not return a Wasm block`);
  assert.equal(compile.value.telemetry.decoded, item.count, `JIT ${item.name}: decoded instruction count`);
  const module = timed(() => new WebAssembly.Module(compile.value.block));
  const memory = guestMemory;
  let loadCalls = 0;
  const runtime = {
    WafexMemoryLoad(address, frameArg, width) {
      assert.equal(frameArg, BigInt(FRAME), 'JIT memory callback received the wrong frame');
      assert.equal(width, 8, 'JIT RET must load one 64-bit return address');
      const view = new DataView(memory.buffer);
      assert(address >= BigInt(STACK_BASE) && address + 8n <= STACK_TOP, 'JIT RET read was outside test stack');
      ++loadCalls;
      return view.getBigUint64(Number(address), true);
    },
    WafexMemoryStore() { throw new Error('unexpected store from ADD/LEA/SHL/RET fixture'); },
  };
  const instantiate = timed(() => {
    return instantiateMemoryBlock(module.value, memory, runtime, {general:true, mem32Table32:true});
  });
  return {compileNs:compile.ns, moduleNs:module.ns, instantiateNs:instantiate.ns,
    telemetry:compile.value.telemetry, module:module.value, memory, run:instantiate.value.exports.run,
    get loadCalls() { return loadCalls; }, resetLoads() { loadCalls = 0; }};
}

function runJitFirst(item, jit) {
  const prep = timed(() => prepareJit(jit.memory, item));
  jit.resetLoads();
  const run = timed(() => jit.run(BigInt(FRAME)));
  assertJitResult(item, run.value, jit.memory, jit.loadCalls, `JIT ${item.name} PC=${item.pc.toString(16)}`);
  return {prepareNs:prep.ns, runNs:run.ns, retLoads:jit.loadCalls};
}

function runJitSteady(item, jit) {
  let result = 0n;
  const sample = timed(() => {
    for (let i = 0; i < steady; ++i) {
      prepareJit(jit.memory, item);
      jit.resetLoads();
      result = jit.run(BigInt(FRAME));
    }
  });
  assertJitResult(item, result, jit.memory, jit.loadCalls, `JIT steady ${item.name} PC=${item.pc.toString(16)}`);
  return sample.ns / steady;
}

const samples = [];
try {
  for (let round = 0; round < rounds; ++round) {
    const ordered = round & 1 ? [...CASES].reverse() : CASES;
    for (const source of ordered) {
      const item = itemFor(source, round);
      const arms = round & 1 ? ['jit','cir'] : ['cir','jit'];
      const built = {};
      for (const arm of arms) {
        if (arm === 'cir') {
          const compile = timed(() => experimental.compiler.compile(item.pc, item.blob, 8, JIT_PAGES, {coldTrial:true}));
          assert(compile.value.coldIR instanceof Uint8Array, `experimental ${item.name}: no cold CIR output`);
          assert.equal(compile.value.telemetry.decoded, item.count, `experimental ${item.name}: decoded instruction count`);
          assert.equal(compile.value.telemetry.postRA, true, `experimental ${item.name}: expected post-RA CIR`);
          built.cir = {blob:compile.value.coldIR, compileNs:compile.ns, telemetry:compile.value.telemetry};
        } else {
          built.jit = buildJit(item);
        }
      }

      const firstOrder = round & 1 ? ['jit','cir'] : ['cir','jit'];
      for (const arm of firstOrder) {
        if (arm === 'cir') {
          const first = interpreterCall({...item, blob:built.cir.blob});
          built.cir.prepareNs = first.prepareNs;
          built.cir.firstRunNs = first.runNs;
        }
        else {
          const first = runJitFirst(item, built.jit);
          built.jit.prepareNs = first.prepareNs;
          built.jit.runNs = first.runNs;
          built.jit.retLoads = first.retLoads;
        }
      }
      const steadyOrder = [...firstOrder].reverse();
      for (const arm of steadyOrder) {
        if (arm === 'cir') built.cir.steadyNs = interpreterSteady({...item, blob:built.cir.blob});
        else built.jit.steadyNs = runJitSteady(item, built.jit);
      }

      const row = {
        round, name:item.name, pc:`0x${item.pc.toString(16)}`, cl:item.cl ?? null,
        decoded:item.count,
        experimental:{compileNs:built.cir.compileNs, prepareNs:built.cir.prepareNs,
          firstRunNs:built.cir.firstRunNs,
          coldTotalNs:built.cir.compileNs + built.cir.prepareNs + built.cir.firstRunNs,
          steadyNsPerRun:built.cir.steadyNs,
          firstRunIncludesCReset:true, steadyWrapper:'JS loop calling cir_run'},
        originalJit:{compileNs:built.jit.compileNs, moduleNs:built.jit.moduleNs,
          instantiateNs:built.jit.instantiateNs, prepareNs:built.jit.prepareNs,
          firstRunNs:built.jit.runNs,
          coldTotalNs:built.jit.compileNs + built.jit.moduleNs + built.jit.instantiateNs + built.jit.prepareNs + built.jit.runNs,
          steadyNsPerRun:built.jit.steadyNs, steadyIncludesJsFrameReset:true,
          telemetryDecoded:built.jit.telemetry.decoded, executedRetLoads:built.jit.retLoads},
      };
      samples.push(row);
      console.log('CIR_JIT_COLD_SAMPLE ' + JSON.stringify(row));
      const lean = interpreterSteadyLean({...item, blob:built.cir.blob});
      const leanRow = {round, name:item.name, pc:`0x${item.pc.toString(16)}`, cl:item.cl ?? null,
        iterations:steady, batchJsCalls:1, batchNs:lean.batchNs,
        interpreterNsPerExecution:lean.nsPerExecution, validatedExecutions:lean.checked,
        setupNs:lean.prepareNs, cirBlobCopyNs:lean.blobCopyNs};
      console.log('CIR_WASM_LEAN_STEADY ' + JSON.stringify(leanRow));
    }
  }
  console.log('CIR_JIT_STARTUP ' + JSON.stringify({
    experimentalCompilerModuleNs:experimental.moduleNs,
    experimentalCompilerInstantiateNs:experimental.instantiateNs,
    originalCompilerModuleNs:original.moduleNs,
    originalCompilerInstantiateNs:original.instantiateNs,
    interpreterModuleNs:interpreterModuleResult.ns,
    interpreterInstantiateNs:interpreterInstanceResult.ns,
  }));
  console.log('CIR_JIT_OK ' + JSON.stringify({samples:samples.length, rounds, steady,
    wrapperNote:'Per-block cold totals exclude one-time compiler and interpreter startup. CIR blob copy is timed separately; cir_run clears and prepares its frame/stack internally. JIT frame seeding is measured separately for the first run and included in steady timing. Each arm runs inside a JS loop. These measurements include Node/V8 and this harness, and do not predict Linux kernel performance.'}));
} finally {
  experimental.compiler.close();
  original.compiler.close();
}
