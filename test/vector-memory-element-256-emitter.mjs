// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';
import { createGuestMemoryImports } from './guest-memory-reference.mjs';

const [probePath, prefix] = process.argv.slice(2);
if (!probePath || !prefix) {
  console.error('usage: node vector-memory-element-256-emitter.mjs <WasmIRProbe> <output-prefix>');
  process.exit(2);
}
fs.mkdirSync(path.dirname(prefix), { recursive: true });

function generate(mode, outputPrefix) {
  for (const suffix of ['.wasm', '.json']) {
    try {
      fs.unlinkSync(outputPrefix + suffix);
    } catch (error) {
      if (error.code !== 'ENOENT') throw error;
    }
  }
  const generated = spawnSync(probePath, [mode, outputPrefix], { encoding: 'utf8' });
  if (generated.status !== 0) {
    process.stderr.write(generated.stdout);
    process.stderr.write(generated.stderr);
    process.exit(generated.status ?? 1);
  }
  const manifest = JSON.parse(fs.readFileSync(outputPrefix + '.json', 'utf8'));
  assert.equal(manifest.kind, 'synthetic-vector-memory-element-256');
  assert.equal(manifest.normal_x86_frontend_path, false, 'this probe directly builds synthetic IR, not an x86 frontend path');
  assert.equal(manifest.fault_case, mode.endsWith('-fault'));
  assert.equal(manifest.standard_load_count + manifest.wasm_load_count, mode.endsWith('-fault') ? 5 : 4);
  assert.equal(manifest.context_load_count, 1);
  assert.equal(manifest.tied_alias_count, 5, 'each live i256 load must be assigned to the same FPR as its tied source');
  assert.equal(manifest.store_count, 2);
  return { manifest, moduleBytes: fs.readFileSync(outputPrefix + '.wasm') };
}

function instantiate({ manifest, moduleBytes }) {
  const module = new WebAssembly.Module(moduleBytes);
  const memory = new WebAssembly.Memory({
    initial: 1n,
    maximum: 1n,
    address: 'i64',
    shared: true,
  });
  const frameBase = Number(manifest.state_pointer);
  const { run } = new WebAssembly.Instance(module, {
    env: {
      memory,
      ...createGuestMemoryImports({
        memory,
        frameBase,
        synchronousFaultOffset: manifest.synchronous_fault_offset,
        memoryFaultAddressOffset: manifest.memory_fault_address_offset,
      }),
    },
  }).exports;
  assert.equal(typeof run, 'function');
  return { memory, frameBase, run };
}

function writePattern(bytes, offset, seed) {
  const pattern = Uint8Array.from({ length: 32 }, (_, index) => (seed + index * 37) & 0xff);
  bytes.set(pattern, offset);
  return pattern;
}

const successPrefix = `${prefix}-success`;
const success = generate('--vector-memory-element-256', successPrefix);
const successRun = instantiate(success);
const successView = new DataView(successRun.memory.buffer);
const successBytes = new Uint8Array(successRun.memory.buffer);
const successFrame = successRun.frameBase;
assert.ok(successFrame + success.manifest.frame_size < successBytes.length, 'CpuStateFrame must fit in memory64');
successBytes.fill(0, successFrame, successFrame + success.manifest.frame_size);
successView.setUint32(successFrame + success.manifest.dispatch_budget_offset, 1, true);
successView.setUint16(successFrame + success.manifest.context_index, 0x9ab4, true);

const source = writePattern(successBytes, successFrame + success.manifest.source256, 0x31);
const secondSource = Uint8Array.from({ length: 32 }, (_, index) => (0xd7 - index * 9) & 0xff);
successBytes.set(secondSource, successFrame + success.manifest.source256 + 32);
successBytes.fill(0x6d, successFrame + success.manifest.destination256, successFrame + success.manifest.destination256 + 64);

const guestInput = Number(BigInt(success.manifest.guest_input_base));
successView.setUint16(guestInput, 0xa1b2, true);
successView.setUint16(guestInput + 2, 0xc3d4, true);
successView.setUint32(guestInput + 4, 0x11223344, true);
successView.setUint16(guestInput + 8, 0x5e6f, true);
const guestStore = Number(BigInt(success.manifest.guest_store_base));
successBytes.fill(0x7c, guestStore, guestStore + 16);

assert.equal(successRun.run(BigInt(success.manifest.state_pointer)), 0n, 'vector-memory block must exit with Continue');
assert.equal(successView.getBigUint64(successFrame + success.manifest.rip_offset, true), BigInt(success.manifest.return_rip));
assert.equal(successView.getUint16(guestStore, true), 0x9ab4, 'context lane 14 must be selected from the high v128 half');
assert.equal(successView.getUint32(guestStore + 4, true), 0x11223344, 'i256 vector store must extract from the high v128 half');
assert.deepEqual(successBytes.slice(guestStore + 2, guestStore + 4), Uint8Array.of(0x7c, 0x7c), 'the i16 store must not overwrite neighbors');
assert.deepEqual(successBytes.slice(guestStore + 8, guestStore + 16), new Uint8Array(8).fill(0x7c), 'the i32 store must not overwrite neighbors');

const expectedFirst = source.slice();
const expectedFirstView = new DataView(expectedFirst.buffer);
expectedFirstView.setUint16(14, 0xa1b2, true);
expectedFirstView.setUint16(16, 0xc3d4, true);
expectedFirstView.setUint32(20, 0x11223344, true);
expectedFirstView.setUint16(28, 0x9ab4, true);
expectedFirstView.setUint16(30, 0x5e6f, true);
assert.deepEqual(
  successBytes.slice(successFrame + success.manifest.destination256, successFrame + success.manifest.destination256 + 32),
  expectedFirst,
  'i256 loads must replace the selected low/high lanes while preserving other lanes and source/destination aliases',
);
assert.deepEqual(
  successBytes.slice(successFrame + success.manifest.destination256 + 32, successFrame + success.manifest.destination256 + 64),
  secondSource,
  'the untouched second i256 register must preserve its high half',
);

const faultPrefix = `${prefix}-fault`;
const fault = generate('--vector-memory-element-256-fault', faultPrefix);
const faultRun = instantiate(fault);
const faultView = new DataView(faultRun.memory.buffer);
const faultBytes = new Uint8Array(faultRun.memory.buffer);
const faultFrame = faultRun.frameBase;
faultBytes.fill(0, faultFrame, faultFrame + fault.manifest.frame_size);
faultView.setUint32(faultFrame + fault.manifest.dispatch_budget_offset, 1, true);
const faultSource = writePattern(faultBytes, faultFrame + fault.manifest.source256, 0x42);
const faultSecondSource = Uint8Array.from({ length: 32 }, (_, index) => (0x93 + index * 13) & 0xff);
faultBytes.set(faultSecondSource, faultFrame + fault.manifest.source256 + 32);
faultBytes.fill(0xa7, faultFrame + fault.manifest.destination256, faultFrame + fault.manifest.destination256 + 64);
const faultStore = Number(BigInt(fault.manifest.guest_store_base));
faultBytes.fill(0x5c, faultStore, faultStore + 16);

assert.equal(faultRun.run(BigInt(fault.manifest.state_pointer)), 6n, 'out-of-bounds vector element load must return GuestFault');
assert.equal(faultView.getBigUint64(faultFrame + fault.manifest.rip_offset, true), BigInt(fault.manifest.guest_entry));
const expectedPF = 1n | (11n << 8n) | (14n << 16n) | (1n << 24n) | (4n << 32n);
assert.equal(faultView.getBigUint64(faultFrame + fault.manifest.synchronous_fault_offset, true), expectedPF);
assert.equal(faultView.getBigUint64(faultFrame + fault.manifest.memory_fault_address_offset, true), BigInt(fault.manifest.fault_address));
assert.deepEqual(
  faultBytes.slice(faultFrame + fault.manifest.destination256, faultFrame + fault.manifest.destination256 + 64),
  new Uint8Array(64).fill(0xa7),
  'a faulting load must not commit either half of the destination pair',
);
assert.deepEqual(
  faultBytes.slice(faultFrame + fault.manifest.source256, faultFrame + fault.manifest.source256 + 32),
  faultSource,
  'a faulting load must not alter the aliased source vector',
);
assert.deepEqual(faultBytes.slice(faultStore, faultStore + 16), new Uint8Array(16).fill(0x5c), 'a fault must prevent later vector stores');

console.log('real FEX IR → RA → Wasm vector-memory emitter → Node passed (i256 low/high loads, context lane, stores, alias, and fault atomicity)');
