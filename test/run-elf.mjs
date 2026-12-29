// SPDX-License-Identifier: MIT
// Development runner for native FEX decoding and Node execution of JIT blocks.
// The write/exit adapter below is a reference boundary for this probe.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { spawnSync } from 'node:child_process';
import { createSoftFloatImports } from './softfloat-query.mjs';
import { createSSEFloatImports } from './sse-float-query.mjs';
import { createSSEFMAImports } from './sse-fma-query.mjs';
import { createSSEHalfImports } from './sse-half-query.mjs';
import { createGuestMemoryImports } from './guest-memory-reference.mjs';

const runnerArguments = process.argv.slice(2);
const faultArguments = runnerArguments.filter(argument => argument.startsWith('--expect-fault='));
assert.ok(faultArguments.length <= 1, 'one expected synchronous fault may be specified');
let expectedFault;
if (faultArguments.length !== 0) {
  const fields = faultArguments[0].slice('--expect-fault='.length).split(',');
  assert.equal(fields.length, 4, 'expected fault uses signal,trap,code,rip');
  const [signal, trap, code] = fields.slice(0, 3).map(Number);
  assert.ok([signal, trap, code].every(value => Number.isInteger(value) && value >= 0 && value <= 255));
  assert.ok(signal >= 1 && signal <= 64);
  expectedFault = { signal, trap, code, rip: BigInt(fields[3]) };
}
const faultErrorArguments = runnerArguments.filter(argument => argument.startsWith('--expect-fault-error='));
assert.ok(faultErrorArguments.length <= 1, 'one fault error code may be specified');
const expectedFaultError = faultErrorArguments.length === 0 ? undefined : Number(faultErrorArguments[0].slice('--expect-fault-error='.length));
assert.ok(expectedFaultError === undefined || (expectedFault && Number.isInteger(expectedFaultError) &&
  expectedFaultError >= 0 && expectedFaultError <= 0xffffffff), 'fault error code requires an expected fault and u32 value');
const initialGprArguments = runnerArguments.filter(argument => argument.startsWith('--initial-gprs='));
assert.ok(initialGprArguments.length <= 1, 'initial GPR values may be specified once');
const faultGprArguments = runnerArguments.filter(argument => argument.startsWith('--expect-fault-gprs='));
assert.ok(faultGprArguments.length <= 1, 'fault GPR expectations may be specified once');
assert.ok(faultGprArguments.length === 0 || expectedFault, 'fault GPR checks require an expected fault');
const faultCarryArguments = runnerArguments.filter(argument => argument.startsWith('--expect-fault-cf='));
assert.ok(faultCarryArguments.length <= 1, 'fault carry expectation may be specified once');
const expectedFaultCarry = faultCarryArguments.length === 0 ? undefined : Number(faultCarryArguments[0].slice('--expect-fault-cf='.length));
assert.ok(expectedFaultCarry === undefined || (expectedFault && (expectedFaultCarry === 0 || expectedFaultCarry === 1)),
  'fault carry expectation must be 0 or 1 and requires an expected fault');
const faultRaxArguments = runnerArguments.filter(argument => argument.startsWith('--expect-fault-rax='));
assert.ok(faultRaxArguments.length <= 1, 'one faulting destination value may be specified');
const expectedFaultRax = faultRaxArguments.length === 0 ? undefined : BigInt(faultRaxArguments[0].slice('--expect-fault-rax='.length));
assert.ok(expectedFaultRax === undefined || expectedFault, 'a faulting destination check requires an expected fault');
const faultXmmArguments = runnerArguments.filter(argument => argument.startsWith('--expect-fault-xmm0='));
assert.ok(faultXmmArguments.length <= 1, 'one faulting XMM0 value may be specified');
const expectedFaultXmm0 = faultXmmArguments.length === 0 ? undefined : BigInt(faultXmmArguments[0].slice('--expect-fault-xmm0='.length));
assert.ok(expectedFaultXmm0 === undefined || (expectedFault && expectedFaultXmm0 >= 0n && expectedFaultXmm0 < (1n << 128n)),
  'a faulting XMM0 check requires an expected fault and an unsigned 128-bit value');
const faultMxcsrArguments = runnerArguments.filter(argument => argument.startsWith('--expect-fault-mxcsr='));
assert.ok(faultMxcsrArguments.length <= 1, 'one faulting MXCSR value may be specified');
const expectedFaultMxcsr = faultMxcsrArguments.length === 0 ? undefined : Number(faultMxcsrArguments[0].slice('--expect-fault-mxcsr='.length));
assert.ok(expectedFaultMxcsr === undefined || (expectedFault && Number.isInteger(expectedFaultMxcsr) &&
  expectedFaultMxcsr >= 0 && expectedFaultMxcsr <= 0xffffffff),
  'a faulting MXCSR check requires an expected fault and an unsigned 32-bit value');
const softwareRNGFlagCount = runnerArguments.filter(argument => argument === '--software-rng').length;
const softwareRNGEnabled = softwareRNGFlagCount === 1;
const x87ReducedFlagCount = runnerArguments.filter(argument => argument === '--x87-reduced').length;
const x87ReducedEnabled = x87ReducedFlagCount === 1;
const expectSMCFlagCount = runnerArguments.filter(argument => argument === '--expect-smc').length;
const expectSMC = expectSMCFlagCount === 1;
const expectCooperativeYieldFlagCount = runnerArguments.filter(argument => argument === '--expect-cooperative-yield').length;
const expectCooperativeYield = expectCooperativeYieldFlagCount === 1;
const runnerFlags = new Set(['--software-rng', '--x87-reduced', '--expect-smc', '--expect-cooperative-yield']);
if (faultArguments.length !== 0) runnerFlags.add(faultArguments[0]);
for (const argument of [...faultErrorArguments, ...initialGprArguments, ...faultGprArguments, ...faultCarryArguments]) {
  runnerFlags.add(argument);
}
if (faultRaxArguments.length !== 0) runnerFlags.add(faultRaxArguments[0]);
if (faultXmmArguments.length !== 0) runnerFlags.add(faultXmmArguments[0]);
if (faultMxcsrArguments.length !== 0) runnerFlags.add(faultMxcsrArguments[0]);
const [probePath, elfPath] = runnerArguments.filter(argument => !runnerFlags.has(argument));
if (!probePath || !elfPath) {
  console.error('usage: node run-elf.mjs [--software-rng] [--x87-reduced] [--expect-smc] [--expect-cooperative-yield] <native WasmIRProbe> <static x86 ELF>');
  process.exit(2);
}
if (softwareRNGFlagCount > 1) {
  console.error('--software-rng may only be specified once');
  process.exit(2);
}
if (x87ReducedFlagCount > 1) {
  console.error('--x87-reduced may only be specified once');
  process.exit(2);
}
if (expectSMCFlagCount > 1) {
  console.error('--expect-smc may only be specified once');
  process.exit(2);
}
if (expectCooperativeYieldFlagCount > 1) {
  console.error('--expect-cooperative-yield may only be specified once');
  process.exit(2);
}

const temporary = fs.mkdtempSync(path.join(os.tmpdir(), 'fex-elf-execution-'));
const inputPath = path.resolve(elfPath);
const executable = path.resolve(probePath);
const probeFlags = softwareRNGEnabled ? ['--software-rng'] : [];
const elfProbeFlags = x87ReducedEnabled ? [...probeFlags, '--x87-reduced'] : probeFlags;
const blocks = new Map();
const cpuidResults = new Map();
const xgetbvResults = new Map();
let sequence = 0;
let pendingRandomResult = null;
let randomQueryCount = 0;
let invalidateCodeCount = 0;
let memoryBackedCompileCount = 0;
let cooperativeYieldCount = 0;
let guestManifest;
let guestMemoryBytes;

const cpuidLaneNames = ['WafexCPUID_EAX', 'WafexCPUID_EBX', 'WafexCPUID_ECX', 'WafexCPUID_EDX'];
const cpuidLaneFields = ['eax', 'ebx', 'ecx', 'edx'];
const maxU32 = 0xffff_ffffn;
const maxU64 = 0xffff_ffff_ffff_ffffn;

function asU32(value, name) {
  assert.equal(typeof value, 'bigint', `${name} must use the Wasm i64/BigInt ABI`);
  assert.ok(value >= 0n && value <= maxU32, `${name} must be a zero-extended u32`);
  return Number(value);
}

function asU64(value, name) {
  assert.equal(typeof value, 'bigint', `${name} must use the Wasm i64/BigInt ABI`);
  assert.ok(value >= 0n && value <= maxU64, `${name} must be an unsigned i64`);
  return value;
}

function runQuery(args, label) {
  const result = spawnSync(executable, [...probeFlags, ...args], { encoding: 'utf8', maxBuffer: 1024 * 1024 });
  if (result.error) throw result.error;
  if (result.status !== 0) {
    throw new Error(`native FEX ${label} query failed (${result.status ?? result.signal})\n${result.stderr}`);
  }
  try {
    return JSON.parse(result.stdout);
  } catch (error) {
    throw new Error(`native FEX ${label} query returned invalid JSON: ${error.message}\n${result.stdout}`);
  }
}

function queryCPUID(functionId, leaf) {
  const key = `${functionId}:${leaf}`;
  if (!cpuidResults.has(key)) {
    const result = runQuery(['--cpuid-query', String(functionId), String(leaf)], 'CPUID');
    for (const field of cpuidLaneFields) {
      assert.ok(Number.isInteger(result[field]) && result[field] >= 0 && result[field] <= 0xffff_ffff,
        `native FEX CPUID ${field} must be a u32`);
    }
    cpuidResults.set(key, result);
  }
  return cpuidResults.get(key);
}

function queryXGetBV(functionId) {
  if (!xgetbvResults.has(functionId)) {
    const result = runQuery(['--xgetbv-query', String(functionId)], 'XGetBV');
    assert.ok(typeof result.value === 'string' && /^0x[0-9a-f]{16}$/i.test(result.value),
      'native FEX XGetBV value must be a 64-bit hexadecimal string');
    xgetbvResults.set(functionId, BigInt(result.value));
  }
  return xgetbvResults.get(functionId);
}

function queryU64(args, label) {
  const result = runQuery(args, label);
  assert.ok(typeof result.value === 'string' && /^0x[0-9a-f]{16}$/i.test(result.value),
    `native FEX ${label} value must be a 64-bit hexadecimal string`);
  return BigInt(result.value);
}

function queryCycleCounter() {
  return queryU64(['--cyclecounter-query'], 'cycle counter');
}

function queryProcessorID() {
  return queryU64(['--processorid-query'], 'ProcessorID');
}

function parseRandomReseed(value) {
  assert.equal(typeof value, 'bigint', 'RDRAND reseed must use the Wasm i64/BigInt ABI');
  assert.ok(value === 0n || value === 1n, 'RDRAND reseed must be zero or one');
  return Number(value);
}

function queryRandom(reseed) {
  const result = runQuery(['--random-query', String(reseed)], 'random');
  assert.ok(typeof result.value === 'string' && /^0x[0-9a-f]{16}$/i.test(result.value),
    'native FEX random value must be a 64-bit hexadecimal string');
  assert.ok(result.valid === 0 || result.valid === 1, 'native FEX random validity must be zero or one');
  const value = BigInt(result.value);
  if (result.valid === 0) assert.equal(value, 0n, 'an invalid native random result must be zero');
  ++randomQueryCount;
  return { value, valid: BigInt(result.valid) };
}

function makeMemoryBackedELF() {
  assert.ok(guestManifest && guestMemoryBytes, 'guest memory must be initialized before recompiling a block');
  const fileBytes = fs.readFileSync(inputPath);
  for (const segment of guestManifest.elf_input.segments) {
    assert.ok(Number.isInteger(segment.flags) && segment.flags >= 0, 'ELF segment flags must be an integer');
    if ((segment.flags & 1) === 0) continue; // PF_X: compile code from the current guest image.
    const address = Number(BigInt(segment.address));
    const fileOffset = Number(BigInt(segment.file_offset));
    const fileSize = Number(BigInt(segment.file_size));
    assert.ok(Number.isSafeInteger(address) && address >= 0);
    assert.ok(Number.isSafeInteger(fileOffset) && fileOffset >= 0);
    assert.ok(Number.isSafeInteger(fileSize) && fileSize >= 0);
    assert.ok(address + fileSize <= guestMemoryBytes.length, 'executable PT_LOAD exceeds guest memory');
    assert.ok(fileOffset + fileSize <= fileBytes.length, 'executable PT_LOAD exceeds the original ELF');
    fileBytes.set(guestMemoryBytes.subarray(address, address + fileSize), fileOffset);
  }

  const memoryELFPath = path.join(temporary, `guest-memory-${sequence}.elf`);
  fs.writeFileSync(memoryELFPath, fileBytes);
  return memoryELFPath;
}

function compileBlock(rip, fromGuestMemory = false) {
  const prefix = path.join(temporary, `block-${sequence++}`);
  const compilePath = fromGuestMemory ? makeMemoryBackedELF() : inputPath;
  if (fromGuestMemory) ++memoryBackedCompileCount;
  const args = [...elfProbeFlags, '--elf', compilePath, prefix];
  if (rip !== undefined) args.push('--entry', `0x${rip.toString(16)}`);
  const result = spawnSync(executable, args, { encoding: 'utf8', maxBuffer: 8 * 1024 * 1024 });
  if (result.error) throw result.error;
  if (result.status !== 0) {
    throw new Error(`FEX IR compilation failed (${result.status ?? result.signal})\n${result.stderr}`);
  }
  if (expectedFault && process.env.WAFEX_TRACE_GUEST_FAULT_IR === '1') {
    console.error(`Guest IR trace for ${path.basename(compilePath)}:\n${result.stderr ?? ''}`);
  }
  return { prefix, manifest: JSON.parse(fs.readFileSync(`${prefix}.json`, 'utf8')) };
}

try {
  const first = compileBlock();
  const manifest = first.manifest;
  guestManifest = manifest;
  assert.ok(manifest.elf_input, 'the probe must describe its ELF input');
  assert.ok(Number.isInteger(manifest.memory_pages) && manifest.memory_pages > 0);
  assert.ok(manifest.memory_pages <= 4096, 'the probe window is bounded to 256 MiB');
  const memory = new WebAssembly.Memory({
    initial: BigInt(manifest.memory_pages),
    maximum: BigInt(manifest.memory_pages),
    address: 'i64',
    shared: true,
  });
  const bytes = new Uint8Array(memory.buffer);
  const view = new DataView(memory.buffer);
  const input = fs.readFileSync(inputPath);
  for (const segment of manifest.elf_input.segments) {
    const address = Number(BigInt(segment.address));
    const memorySize = Number(BigInt(segment.mem_size));
    const offset = Number(BigInt(segment.file_offset));
    const fileSize = Number(BigInt(segment.file_size));
    assert.ok(Number.isSafeInteger(address) && address >= 65536);
    assert.ok(Number.isSafeInteger(memorySize) && memorySize >= fileSize);
    assert.ok(address + memorySize <= bytes.length);
    assert.ok(Number.isSafeInteger(offset) && offset >= 0);
    assert.ok(Number.isSafeInteger(fileSize) && fileSize >= 0 && offset + fileSize <= input.length);
    bytes.fill(0, address, address + memorySize);
    bytes.set(input.subarray(offset, offset + fileSize), address);
  }
  for (const relocation of manifest.elf_input.relocations ?? []) {
    const address = Number(BigInt(relocation.address));
    assert.ok(Number.isSafeInteger(address) && address >= 65536 && address + 8 <= bytes.length);
    view.setBigUint64(address, BigInt.asUintN(64, BigInt(relocation.value)), true);
  }
  guestMemoryBytes = bytes;

  const frameBase = 4096;
  const frame = manifest.frame;
  assert.ok(frame.size > 0 && frameBase + frame.size <= 65536);
  assert.equal(frame.register_size, 8);
  assert.ok(Number.isSafeInteger(frame.synchronous_fault_offset) && frame.synchronous_fault_offset >= 0 &&
    frame.synchronous_fault_offset + 8 <= frame.size, 'synchronous fault record must fit inside CpuStateFrame');
  assert.ok(Number.isSafeInteger(frame.memory_fault_address_offset) && frame.memory_fault_address_offset >= 0 &&
    frame.memory_fault_address_offset + 8 <= frame.size, 'memory fault address must fit inside CpuStateFrame');
  assert.ok(Number.isSafeInteger(frame.cooperative_dispatch_budget_offset) && frame.cooperative_dispatch_budget_offset >= 0,
    'cooperative dispatch budget offset must be a non-negative safe integer');
  assert.equal(frame.cooperative_dispatch_budget_size, 4, 'cooperative dispatch budget must be a 32-bit field');
  assert.ok(frame.cooperative_dispatch_budget_offset + frame.cooperative_dispatch_budget_size <= frame.size,
    'cooperative dispatch budget must fit inside CpuStateFrame');
  const setCooperativeDispatchBudget = () => view.setUint32(frameBase + frame.cooperative_dispatch_budget_offset, 64, true);
  const getCooperativeDispatchBudget = () => view.getUint32(frameBase + frame.cooperative_dispatch_budget_offset, true);
  const registerOffset = index => frameBase + frame.gregs_offset + index * frame.register_size;
  const register = index => view.getBigUint64(registerOffset(index), true);
  const setRegister = (index, value) => view.setBigUint64(registerOffset(index), BigInt.asUintN(64, value), true);
  const parseGprAssignments = (argument, optionName) => {
    if (argument === undefined) return [];
    const assignments = argument.slice(optionName.length).split(',');
    const seen = new Set();
    return assignments.map(assignment => {
      const match = /^([a-z][a-z0-9]*):(.+)$/i.exec(assignment);
      assert.ok(match, `${optionName} entries must use register:value`);
      const name = match[1].toLowerCase();
      const index = frame[`${name}_index`];
      assert.ok(Number.isInteger(index) && index >= 0 && index < 16, `${name} is not a supported GPR`);
      assert.ok(!seen.has(name), `${name} is specified more than once`);
      seen.add(name);
      return { name, index, value: BigInt(match[2]) };
    });
  };
  const initialGprs = parseGprAssignments(initialGprArguments[0], '--initial-gprs=');
  const expectedFaultGprs = parseGprAssignments(faultGprArguments[0], '--expect-fault-gprs=');
  const setRip = value => view.setBigUint64(frameBase + frame.rip_offset, value, true);
  const getRip = () => view.getBigUint64(frameBase + frame.rip_offset, true);
  bytes.fill(0, frameBase, frameBase + frame.size);
  assert.ok(Number.isSafeInteger(frame.named_vector_constants_offset) && frame.named_vector_constants_offset >= 0,
    'named vector constants offset must be a non-negative safe integer');
  assert.ok(Number.isSafeInteger(frame.named_vector_constants_size) && frame.named_vector_constants_size >= 0,
    'named vector constants size must be a non-negative safe integer');
  assert.ok(frame.named_vector_constants_offset + frame.named_vector_constants_size <= frame.size,
    'named vector constants must fit inside CpuStateFrame');
  assert.ok(Array.isArray(manifest.named_vector_constants_bytes), 'probe must export named vector constant bytes');
  assert.equal(manifest.named_vector_constants_bytes.length, frame.named_vector_constants_size,
    'named vector constant byte count must match the frame layout');
  for (const [index, value] of manifest.named_vector_constants_bytes.entries()) {
    assert.ok(Number.isInteger(value) && value >= 0 && value <= 255,
      `named vector constant byte ${index} must be an integer from 0 through 255`);
  }
  bytes.set(Uint8Array.from(manifest.named_vector_constants_bytes), frameBase + frame.named_vector_constants_offset);
  bytes.set(frame.reset_flags, frameBase + frame.flags_offset);
  view.setUint32(frameBase + frame.pf_offset, frame.reset_pf, true);
  view.setUint32(frameBase + frame.af_offset, frame.reset_af, true);
  view.setUint32(frameBase + frame.mxcsr_offset, frame.reset_mxcsr, true);
  view.setUint16(frameBase + frame.fcw_offset, frame.reset_fcw, true);
  for (const field of ['rax_index', 'rdx_index', 'rsp_index', 'rsi_index', 'rdi_index']) {
    assert.ok(Number.isInteger(frame[field]) && frame[field] >= 0 && frame[field] < 16);
  }
  const initialRSP = BigInt(manifest.initial_stack.rsp);
  const initialStack = Uint8Array.from(manifest.initial_stack.bytes);
  assert.equal(initialRSP % 16n, 0n, 'the ELF initial stack must be 16-byte aligned');
  assert.ok(initialRSP >= BigInt(manifest.stack_top) - 1024n * 1024n);
  assert.equal(initialRSP + BigInt(initialStack.length), BigInt(manifest.stack_top));
  bytes.set(initialStack, Number(initialRSP));
  setRegister(frame.rsp_index, initialRSP);
  for (const { index, value } of initialGprs) setRegister(index, value);
  setRip(BigInt(manifest.guest_entry));

  function assertFrameArgument(value) {
    assert.equal(value, BigInt(frameBase), 'system-info import received an unexpected guest frame');
  }

  const executableSegments = manifest.elf_input.segments.filter(segment => (segment.flags & 1) !== 0).map(segment => {
    const address = BigInt(segment.address);
    const memorySize = BigInt(segment.mem_size);
    assert.ok(address >= 0n && memorySize >= 0n && address + memorySize <= BigInt(bytes.length),
      'executable PT_LOAD range must fit guest memory');
    return { address, end: address + memorySize };
  });
  assert.ok(executableSegments.length > 0, 'the ELF must have an executable PT_LOAD segment');

  const systemImports = { memory };
  Object.assign(systemImports, createGuestMemoryImports({
    memory,
    frameBase,
    synchronousFaultOffset: frame.synchronous_fault_offset,
    memoryFaultAddressOffset: frame.memory_fault_address_offset,
  }));
  Object.assign(systemImports, createSSEFloatImports({ query: runQuery, memory, frameBase, mxcsrOffset: frame.mxcsr_offset }));
  Object.assign(systemImports, createSSEFMAImports({ query: runQuery, memory, frameBase, mxcsrOffset: frame.mxcsr_offset }));
  Object.assign(systemImports, createSSEHalfImports({ query: runQuery, memory, frameBase, mxcsrOffset: frame.mxcsr_offset }));
  Object.assign(systemImports, createSoftFloatImports({
    query: runQuery,
    memory,
    frameBase,
    fcwOffset: frame.fcw_offset,
    invalidOffset: frame.x87_invalid_offset,
    x87FlagsBaseOffset: frame.x87_flags_base_offset,
  }));
  for (let lane = 0; lane < cpuidLaneNames.length; ++lane) {
    const field = cpuidLaneFields[lane];
    systemImports[cpuidLaneNames[lane]] = (framePointer, functionArg, leafArg) => {
      assertFrameArgument(framePointer);
      const functionId = asU32(functionArg, 'CPUID function');
      const leaf = asU32(leafArg, 'CPUID leaf');
      return BigInt(queryCPUID(functionId, leaf)[field]);
    };
  }
  systemImports.WafexXGetBV = (framePointer, functionArg) => {
    assertFrameArgument(framePointer);
    return queryXGetBV(asU32(functionArg, 'XGetBV function'));
  };
  systemImports.WafexCycleCounter = framePointer => {
    assertFrameArgument(framePointer);
    return queryCycleCounter();
  };
  systemImports.WafexProcessorID = framePointer => {
    assertFrameArgument(framePointer);
    return queryProcessorID();
  };
  systemImports.WafexInvalidateCode = (framePointer, guestEntryArgument) => {
    assertFrameArgument(framePointer);
    const guestEntry = asU64(guestEntryArgument, 'code invalidation entry');
    assert.ok(executableSegments.some(segment => guestEntry >= segment.address && guestEntry < segment.end),
      `code invalidation entry 0x${guestEntry.toString(16)} must lie in an executable PT_LOAD`);
    assert.ok(blocks.delete(guestEntry),
      `code invalidation entry 0x${guestEntry.toString(16)} must identify a cached Wasm block`);
    ++invalidateCodeCount;
  };
  systemImports.WafexRandomValue = (framePointer, reseedArgument) => {
    assertFrameArgument(framePointer);
    const reseed = parseRandomReseed(reseedArgument);
    assert.equal(pendingRandomResult, null, 'a random value query cannot start before the prior pair is consumed');
    const result = queryRandom(reseed);
    pendingRandomResult = { framePointer, reseed, ...result };
    return result.value;
  };
  systemImports.WafexRandomValid = (framePointer, reseedArgument) => {
    assertFrameArgument(framePointer);
    const reseed = parseRandomReseed(reseedArgument);
    assert.notEqual(pendingRandomResult, null, 'a random validity query must consume a pending value query');
    assert.equal(pendingRandomResult.framePointer, framePointer, 'random getter pair must use the same guest frame');
    assert.equal(pendingRandomResult.reseed, reseed, 'random getter pair must use the same reseed request');
    const valid = pendingRandomResult.valid;
    pendingRandomResult = null;
    return valid;
  };

  async function install(compilation) {
    assert.deepEqual(compilation.manifest.frame, frame, 'all blocks must share one frame layout');
    assert.equal(compilation.manifest.memory_pages, manifest.memory_pages);
    const module = await WebAssembly.compile(fs.readFileSync(`${compilation.prefix}.wasm`));
    const imports = WebAssembly.Module.imports(module);
    assert.deepEqual(imports.filter(item => item.kind === 'memory'), [
      { module: 'env', name: 'memory', kind: 'memory' },
    ], 'each block imports only the shared guest memory');
    assert.ok(imports.every(item => item.module === 'env'), 'all block imports must use env');
    const functionImports = imports.filter(item => item.kind === 'function').map(item => item.name);
    const allowedFunctionImports = new Set([
      'WafexValidateCodeBytes',
      'WafexMemoryLoad',
      'WafexMemoryStore',
      'WafexMemoryAtomic',
      'WafexMemoryLoadVectorLow',
      'WafexMemoryLoadVectorHigh',
      'WafexMemoryStoreVectorScalar',
      'WafexMemoryCAS128Low',
      'WafexMemoryCAS128High',
      ...cpuidLaneNames,
      'WafexXGetBV',
      'WafexCycleCounter',
      'WafexProcessorID',
      'WafexRandomValue',
      'WafexRandomValid',
      'WafexInvalidateCode',
      'WafexSoftFloatBinaryLow',
      'WafexSoftFloatBinaryHigh',
      'WafexSoftFloatConvertLow',
      'WafexSoftFloatConvertHigh',
      'WafexSoftFloatUnaryLow',
      'WafexSoftFloatUnaryHigh',
      'WafexSoftFloatToIntegerScalar',
      'WafexSSEFloat32Low',
      'WafexSSEFloat32High',
      'WafexSSEFloat64Low',
      'WafexSSEFloat64High',
      'WafexSSEFMA32Bits',
      'WafexSSEFMA32Flags',
      'WafexSSEFMA64Bits',
      'WafexSSEFMA64Flags',
      'WafexSSEHalfConvertBits',
      'WafexSSEHalfConvertFlags',
    ]);
    assert.ok(functionImports.every(name => allowedFunctionImports.has(name)), 'block imports an unknown system function');
    assert.equal(new Set(functionImports).size, functionImports.length, 'block contains duplicate function imports');
    const cpuidImportCount = functionImports.filter(name => cpuidLaneNames.includes(name)).length;
    assert.ok(cpuidImportCount === 0 || cpuidImportCount === cpuidLaneNames.length,
      'CPUID scalar imports must include either all four lanes or none');
    const randomImportCount = functionImports.filter(name => name === 'WafexRandomValue' || name === 'WafexRandomValid').length;
    assert.ok(randomImportCount === 0 || randomImportCount === 2,
      'RDRAND scalar imports must include both value and valid getters or none');
    const halfImportCount = functionImports.filter(name => name === 'WafexSSEHalfConvertBits' ||
      name === 'WafexSSEHalfConvertFlags').length;
    assert.ok(halfImportCount === 0 || halfImportCount === 2, 'SSE half imports must include both result and flags or none');
    for (const kind of ['Binary', 'Convert', 'Unary']) {
      const count = functionImports.filter(name => name === `WafexSoftFloat${kind}Low` ||
        name === `WafexSoftFloat${kind}High`).length;
      assert.ok(count === 0 || count === 2, 'SoftFloat imports must include both result halves or none');
    }
    const vectorLoadImportCount = functionImports.filter(name => name === 'WafexMemoryLoadVectorLow' ||
      name === 'WafexMemoryLoadVectorHigh').length;
    assert.ok(vectorLoadImportCount === 0 || vectorLoadImportCount === 2,
      'vector memory loads must include both low and high imports');
    const cas128ImportCount = functionImports.filter(name => name === 'WafexMemoryCAS128Low' ||
      name === 'WafexMemoryCAS128High').length;
    assert.ok(cas128ImportCount === 0 || cas128ImportCount === 2,
      'CAS128 must include both low and high imports');
    const instance = await WebAssembly.instantiate(module, { env: systemImports });
    blocks.set(BigInt(compilation.manifest.guest_entry), instance.exports.run);
  }
  await install(first);

  let exitCode;
  let observedExpectedFault = false;
  for (let step = 0; step < 10000; ++step) {
    const rip = getRip();
    if (!blocks.has(rip)) await install(compileBlock(rip, true));
    setCooperativeDispatchBudget();
    const reason = blocks.get(rip)(BigInt(frameBase));
    assert.equal(pendingRandomResult, null, 'each Wasm block must consume any RDRAND value/valid pair');
    if (reason === 0n) {
      if (getCooperativeDispatchBudget() === 0) ++cooperativeYieldCount;
      continue;
    }
    if (reason === 6n) {
      assert.ok(expectedFault, 'an unexpected synchronous guest fault occurred');
      const offset = frame.synchronous_fault_offset;
      assert.ok(Number.isSafeInteger(offset) && offset >= 0 && offset + 8 <= frame.size);
      const record = view.getBigUint64(frameBase + offset, true);
      const expectedRecord = 1n | (BigInt(expectedFault.signal) << 8n) |
        (BigInt(expectedFault.trap) << 16n) | (BigInt(expectedFault.code) << 24n);
      assert.equal(record & 0xffff_ffffn, expectedRecord, 'guest fault must publish its complete signal/trap metadata');
      if (expectedFaultError !== undefined) {
        assert.equal(Number((record >> 32n) & 0xffff_ffffn), expectedFaultError, 'guest fault error code must match');
      }
      assert.equal(getRip(), expectedFault.rip, 'guest fault must retain the faulting instruction address');
      if (expectedFaultRax !== undefined) {
        assert.equal(register(frame.rax_index), expectedFaultRax, 'faulting conversion must preserve its destination register');
      }
      for (const { name, index, value } of expectedFaultGprs) {
        assert.equal(register(index), value, `faulting instruction must preserve ${name.toUpperCase()}`);
      }
      if (expectedFaultCarry !== undefined) {
        assert.ok(Number.isSafeInteger(frame.flags_offset) && Number.isInteger(frame.rflag_nzcv_index));
        const expectedFlags = [...frame.reset_flags];
        let expectedNZCV = 0n;
        for (let index = 0; index < 4; ++index) {
          expectedNZCV |= BigInt(expectedFlags[frame.rflag_nzcv_index + index] ?? 0) << BigInt(index * 8);
        }
        // CpuStateFrame stores NZCV bit 29 as inverted carry (!CF), while
        // this option describes architectural CF. Keep the comparison in the
        // frame's representation instead of setting the raw bit directly.
        expectedNZCV = expectedFaultCarry === 1 ? expectedNZCV & ~(1n << 29n) : expectedNZCV | (1n << 29n);
        for (let index = 0; index < 4; ++index) {
          expectedFlags[frame.rflag_nzcv_index + index] = Number((expectedNZCV >> BigInt(index * 8)) & 0xffn);
        }
        const actualFlags = Array.from(bytes.subarray(frameBase + frame.flags_offset,
          frameBase + frame.flags_offset + expectedFlags.length));
        assert.deepEqual(actualFlags, expectedFlags, 'faulting instruction must preserve the complete EFLAGS state');
      }
      if (expectedFaultXmm0 !== undefined) {
        assert.ok(Number.isSafeInteger(frame.xmm0_offset), 'probe must publish the XMM0 frame offset');
        const offset = frameBase + frame.xmm0_offset;
        const view = new DataView(memory.buffer);
        const actual = view.getBigUint64(offset, true) | (view.getBigUint64(offset + 8, true) << 64n);
        assert.equal(actual, expectedFaultXmm0, 'faulting vector instruction must preserve XMM0');
      }
      if (expectedFaultMxcsr !== undefined) {
        assert.equal(new DataView(memory.buffer).getUint32(frameBase + frame.mxcsr_offset, true), expectedFaultMxcsr,
          'faulting instruction must publish the expected MXCSR controls and status');
      }
      observedExpectedFault = true;
      exitCode = 0;
      break;
    }
    assert.equal(reason, 1n, 'only dispatch continuation and syscall handoff are supported');
    const syscall = register(frame.rax_index);
    if (syscall === 60n || syscall === 231n) {
      exitCode = Number(register(frame.rdi_index) & 255n);
      break;
    }
    assert.equal(syscall, 1n, 'this development adapter implements write and exit only');
    const fd = Number(register(frame.rdi_index));
    assert.ok(fd === 1 || fd === 2, 'development writes target stdout or stderr');
    const offset = Number(register(frame.rsi_index));
    const count = Number(register(frame.rdx_index));
    assert.ok(Number.isSafeInteger(offset) && offset >= 0);
    assert.ok(Number.isSafeInteger(count) && count >= 0 && offset + count <= bytes.length);
    const written = fs.writeSync(fd, bytes, offset, count);
    setRegister(frame.rax_index, BigInt(written));
    // Existing FEX Linux HLE advances past the two-byte syscall instruction.
    setRip(getRip() + 2n);
  }
  assert.notEqual(exitCode, undefined, 'the program must exit within the development step bound');
  if (expectedFault) assert.ok(observedExpectedFault, 'the expected synchronous fault must occur');
  if (expectSMC) {
    assert.ok(invalidateCodeCount > 0, 'the SMC fixture must invoke WafexInvalidateCode');
    assert.ok(memoryBackedCompileCount > 0, 'the SMC fixture must recompile from current guest executable bytes');
  }
  if (expectCooperativeYield) {
    assert.ok(cooperativeYieldCount >= 2, 'the cooperative loop fixture must exhaust the dispatch budget at least twice');
    console.error(`cooperative dispatch budget exhausted ${cooperativeYieldCount} times`);
  }
  console.error(`static x86 ELF → native FEX IR → Node Wasm blocks completed, exit=${exitCode}`);
  if (invalidateCodeCount !== 0 || expectSMC) {
    console.error(`SMC invalidations=${invalidateCodeCount}, recompiles from guest memory=${memoryBackedCompileCount}`);
    console.error('invalidating a cache entry leaves an already-running Wasm instance alive until its current call returns');
  }
  console.error('system-info imports query native FEX lazily; CPUID lanes share one cached (function, leaf) result');
  console.error('CycleCounter and ProcessorID query their real helpers on each call');
  console.error(`RDRAND queries used fresh native getrandom results per instruction, count=${randomQueryCount}`);
  console.error('write/exit used the probe reference adapter; Linux syscall execution remains a separate acceptance stage');
  process.exitCode = exitCode;
} finally {
  fs.rmSync(temporary, { recursive: true, force: true });
}
