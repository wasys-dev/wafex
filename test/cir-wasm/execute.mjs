// SPDX-License-Identifier: MIT

const RETURN_RIP = 0x400100n;
const STACK_BASE = 0x700000n;
const STACK_BYTES = 4096n;
const INITIAL_RAX = 0x123456789abcdef0n;
const MASK64 = (1n << 64n) - 1n;
const EXPECTED_PC = new Map([
  ['add', 0x400000n],
  ['lea', 0x400040n],
  ['shl', 0x400080n],
]);
function assert(condition, message) {
  if (!condition) throw new Error(message);
}

function assertEqual(actual, expected, message) {
  if (actual !== expected) throw new Error(`${message}: got ${String(actual)}, expected ${String(expected)}`);
}

function validateCases(cases) {
  assert(Array.isArray(cases) && cases.length === EXPECTED_PC.size, 'cases must contain exactly add, lea, and shl');
  const byName = new Map();
  for (const item of cases) {
    assert(item && typeof item === 'object', 'each case must be an object');
    assert(EXPECTED_PC.has(item.name), `unsupported CIR case name: ${String(item.name)}`);
    assert(!byName.has(item.name), `duplicate CIR case: ${item.name}`);
    assert(typeof item.pc === 'bigint' && item.pc === EXPECTED_PC.get(item.name), `${item.name} has the wrong PC`);
    assert(item.blob instanceof Uint8Array && item.blob.byteLength > 0, `${item.name}.blob must be a nonempty Uint8Array`);
    byName.set(item.name, item);
  }
  for (const name of EXPECTED_PC.keys()) assert(byName.has(name), `missing CIR case: ${name}`);
  return byName;
}

function readRun(exports, returnedStatus, label, expectedRax, expectedInsns, budget) {
  const result = {
    status: exports.cir_status(),
    completedInsns: exports.cir_completed_insns(),
    nextRip: exports.cir_next_rip(),
    taken: exports.cir_taken(),
    committedStore: exports.cir_committed_store(),
    frameUnchanged: exports.cir_frame_unchanged(),
    rax: exports.cir_rax(),
    rsp: exports.cir_rsp(),
    rip: exports.cir_rip(),
    memReads: exports.cir_mem_reads(),
    memProbes: exports.cir_mem_probes(),
    memWrites: exports.cir_mem_writes(),
    budget,
  };
  assertEqual(returnedStatus, result.status, `${label}: return/status mismatch`);
  assertEqual(result.status, 0, `${label}: interpreter status`);
  assertEqual(result.completedInsns, expectedInsns, `${label}: consumed guest instructions`);
  assertEqual(result.nextRip, RETURN_RIP, `${label}: result next RIP`);
  assertEqual(result.rip, RETURN_RIP, `${label}: frame RIP`);
  assertEqual(result.rax, expectedRax & MASK64, `${label}: RAX`);
  assertEqual(result.rsp, STACK_BASE + STACK_BYTES, `${label}: RSP after RET`);
  assertEqual(result.taken, 1, `${label}: RET taken bit`);
  assertEqual(result.committedStore, 0, `${label}: committed stores`);
  assertEqual(result.frameUnchanged, 0, `${label}: successful execution changed frame`);
  assertEqual(result.memReads, 1, `${label}: stack return reads`);
  assertEqual(result.memProbes, 0, `${label}: write probes`);
  assertEqual(result.memWrites, 0, `${label}: writes`);
  return result;
}

function readBudgetFailure(exports, returnedStatus, label, pc, budget) {
  const result = {
    status: exports.cir_status(),
    completedInsns: exports.cir_completed_insns(),
    nextRip: exports.cir_next_rip(),
    taken: exports.cir_taken(),
    committedStore: exports.cir_committed_store(),
    frameUnchanged: exports.cir_frame_unchanged(),
    rax: exports.cir_rax(),
    rsp: exports.cir_rsp(),
    rip: exports.cir_rip(),
    memReads: exports.cir_mem_reads(),
    memProbes: exports.cir_mem_probes(),
    memWrites: exports.cir_mem_writes(),
    budget,
  };
  assertEqual(returnedStatus, result.status, `${label}: return/status mismatch`);
  assertEqual(result.status, 9, `${label}: insufficient-budget status`);
  assertEqual(result.completedInsns, 0, `${label}: completed instructions on budget failure`);
  assertEqual(result.nextRip, 0n, `${label}: next RIP on budget failure`);
  assertEqual(result.taken, 0, `${label}: taken bit on budget failure`);
  assertEqual(result.committedStore, 0, `${label}: stores on budget failure`);
  assertEqual(result.frameUnchanged, 1, `${label}: frame must remain unchanged`);
  assertEqual(result.rax, INITIAL_RAX, `${label}: RAX on budget failure`);
  assertEqual(result.rsp, STACK_BASE + STACK_BYTES - 8n, `${label}: RSP on budget failure`);
  assertEqual(result.rip, pc, `${label}: RIP on budget failure`);
  assertEqual(result.memReads, 0, `${label}: memory reads on budget failure`);
  assertEqual(result.memProbes, 0, `${label}: memory probes on budget failure`);
  assertEqual(result.memWrites, 0, `${label}: memory writes on budget failure`);
  return result;
}

/** Execute fixed FEX-produced CIR blobs in the production ColdIR2BExecute C. */
export function runCirCases(wasmBytes, cases, edgeCases = []) {
  assert(wasmBytes instanceof Uint8Array || wasmBytes instanceof ArrayBuffer, 'wasmBytes must be Uint8Array or ArrayBuffer');
  const byName = validateCases(cases);
  const module = new WebAssembly.Module(wasmBytes);
  const instance = new WebAssembly.Instance(module, {});
  const {memory, cir_blob_ptr, cir_blob_capacity, cir_run} = instance.exports;
  assert(memory instanceof WebAssembly.Memory, 'Wasm module must export memory');
  assert(typeof cir_blob_ptr === 'function' && typeof cir_blob_capacity === 'function' && typeof cir_run === 'function',
    'Wasm module is missing CIR input exports');
  const blobPtr = cir_blob_ptr();
  const blobCapacity = cir_blob_capacity();
  for (const {name, blob, pc, bits, bytes} of edgeCases) {
    assert(blob.byteLength > 0 && blob.byteLength <= blobCapacity, name + ' CIR size');
    new Uint8Array(memory.buffer, blobPtr, blob.byteLength).set(blob);
    const status = bits
      ? instance.exports.cir_verify_divwide(pc, blob.byteLength, bits)
      : instance.exports.cir_verify_alignment(pc, blob.byteLength, bytes);
    assert.equal(status, 0, name + ' retirement/rollback step ' + status);
    console.log('CIR_EDGE_EXECUTED', name, blob.byteLength);
  }
  const outputs = [];

  const execute = (item, inputs, expectedRax, expectedInsns, budget, label) => {
    assert(item.blob.byteLength <= blobCapacity, `${item.name}.blob exceeds C input capacity`);
    new Uint8Array(memory.buffer, blobPtr, item.blob.byteLength).set(item.blob);
    const returnedStatus = cir_run(item.blob.byteLength, item.pc, budget,
      inputs.rbx, inputs.rcx, inputs.rdi, inputs.rsi, RETURN_RIP);
    if (budget < expectedInsns) {
      return readBudgetFailure(instance.exports, returnedStatus, label, item.pc, budget);
    }
    return readRun(instance.exports, returnedStatus, label, expectedRax, expectedInsns, budget);
  };

  const add = byName.get('add');
  const addInputs = {rbx: 40n, rcx: 2n, rdi: 0n, rsi: 0n};
  outputs.push({name: 'add', cl: null,
    success: execute(add, addInputs, 42n, 3, 3, 'add'),
    budgetFailure: execute(add, addInputs, 0n, 3, 2, 'add budget')});

  const lea = byName.get('lea');
  const leaInputs = {rbx: 0n, rcx: 0n, rdi: 0x1000n, rsi: 0x20n};
  outputs.push({name: 'lea', cl: null,
    success: execute(lea, leaInputs, 0x1088n, 2, 2, 'lea'),
    budgetFailure: execute(lea, leaInputs, 0n, 2, 1, 'lea budget')});

  const shl = byName.get('shl');
  for (const cl of [0, 1, 64]) {
    const inputs = {rbx: 0x55n, rcx: BigInt(cl), rdi: 0n, rsi: 0n};
    const expectedRax = (0x55n << BigInt(cl & 63)) & MASK64;
    outputs.push({name: 'shl', cl,
      success: execute(shl, inputs, expectedRax, 3, 3, `shl CL=${cl}`),
      budgetFailure: execute(shl, inputs, 0n, 3, 2, `shl CL=${cl} budget`)});
  }

  return {runs: outputs, cases: cases.map(({name, pc, blob}) => ({name, pc, blobBytes: blob.byteLength}))};
}
