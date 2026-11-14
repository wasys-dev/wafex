// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';
import { createGuestMemoryImports } from './guest-memory-reference.mjs';

const [probePath, prefix] = process.argv.slice(2);
if (!probePath || !prefix) {
  console.error('usage: node vector-broadcast-256-emitter.mjs <WasmIRProbe> <output-prefix>');
  process.exit(2);
}
fs.mkdirSync(path.dirname(prefix), { recursive: true });

function generate(mode, outputPrefix, faultCase) {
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
  assert.equal(manifest.kind, 'synthetic-vector-broadcast-256');
  assert.equal(manifest.normal_x86_frontend_path, false, 'this probe builds synthetic IR, not a normal x86 frontend path');
  assert.equal(manifest.fault_case, faultCase);
  assert.equal(manifest.wasm_broadcast_count, faultCase ? 1 : 5);
  assert.equal(manifest.legacy_broadcast_count, 0, 'the normal Wasm memory-effects pass must replace the legacy op');
  assert.equal(manifest.dead_wasm_broadcast_count, faultCase ? 1 : 0);
  return { manifest, module: new WebAssembly.Module(fs.readFileSync(outputPrefix + '.wasm')) };
}

function instantiate({ manifest, module }) {
  const memory = new WebAssembly.Memory({ initial: 1n, maximum: 1n, address: 'i64', shared: true });
  const frameBase = Number(manifest.state_pointer);
  const imports = WebAssembly.Module.imports(module);
  assert.ok(imports.some(item => item.kind === 'memory' && item.module === 'env' && item.name === 'memory'));
  assert.ok(imports.some(item => item.kind === 'function' && item.name === 'FEXWasmMemoryLoadVectorLow'));
  assert.ok(imports.some(item => item.kind === 'function' && item.name === 'FEXWasmMemoryLoadVectorHigh'));
  const instance = new WebAssembly.Instance(module, {
    env: {
      memory,
      ...createGuestMemoryImports({
        memory,
        frameBase,
        synchronousFaultOffset: manifest.synchronous_fault_offset,
        memoryFaultAddressOffset: manifest.memory_fault_address_offset,
      }),
    },
  });
  assert.equal(typeof instance.exports.run, 'function');
  return { memory, frameBase, run: instance.exports.run };
}

function repeat(pattern, length) {
  const result = new Uint8Array(length);
  for (let offset = 0; offset < length; offset += pattern.length) {
    result.set(pattern.subarray(0, Math.min(pattern.length, length - offset)), offset);
  }
  return result;
}

const success = generate('--vector-broadcast-256', prefix + '-success', false);
const successRun = instantiate(success);
const successBytes = new Uint8Array(successRun.memory.buffer);
const successView = new DataView(successRun.memory.buffer);
const successFrame = successRun.frameBase;
successBytes.fill(0, successFrame, successFrame + success.manifest.frame_size);
successView.setUint32(successFrame + success.manifest.dispatch_budget_offset, 1, true);

const dataBase = Number(BigInt(success.manifest.guest_data_base));
const scalar8 = Uint8Array.of(0xd3);
const scalar16 = new Uint8Array(2);
const scalar32 = new Uint8Array(4);
const scalar64 = new Uint8Array(8);
const block128 = Uint8Array.from({ length: 16 }, (_, index) => (0x31 + index * 17) & 0xff);
const inputView = new DataView(successRun.memory.buffer);
inputView.setUint8(dataBase, scalar8[0]);
inputView.setUint16(dataBase + 8, 0xa17e, true);
inputView.setUint32(dataBase + 16, 0x89abcdef, true);
inputView.setBigUint64(dataBase + 24, 0x0123456789abcdefn, true);
successBytes.set(block128, dataBase + 32);
scalar16.set(successBytes.slice(dataBase + 8, dataBase + 10));
scalar32.set(successBytes.slice(dataBase + 16, dataBase + 20));
scalar64.set(successBytes.slice(dataBase + 24, dataBase + 32));

assert.equal(successRun.run(BigInt(success.manifest.state_pointer)), 0n, 'all successful broadcasts should exit with Continue');
assert.equal(successView.getBigUint64(successFrame + success.manifest.rip_offset, true), BigInt(success.manifest.return_rip));
for (const [index, pattern] of [scalar8, scalar16, scalar32, scalar64, block128].entries()) {
  const outputOffset = successFrame + success.manifest.output_pair_base + index * 32;
  assert.deepEqual(
    successBytes.slice(outputOffset, outputOffset + 32),
    repeat(pattern, 32),
    'i256 broadcast ' + index + ' must fill both v128 halves from one guest read',
  );
}

const fault = generate('--vector-broadcast-256-fault', prefix + '-fault', true);
const faultRun = instantiate(fault);
const faultBytes = new Uint8Array(faultRun.memory.buffer);
const faultView = new DataView(faultRun.memory.buffer);
const faultFrame = faultRun.frameBase;
faultBytes.fill(0, faultFrame, faultFrame + fault.manifest.frame_size);
faultView.setUint32(faultFrame + fault.manifest.dispatch_budget_offset, 1, true);
const faultOutput = faultFrame + fault.manifest.output_pair_base;
faultBytes.fill(0xa5, faultOutput, faultOutput + 64);
assert.equal(faultRun.run(BigInt(fault.manifest.state_pointer)), 6n, 'dead vector broadcast must still report its guest read fault');
assert.equal(faultView.getBigUint64(faultFrame + fault.manifest.rip_offset, true), BigInt(fault.manifest.guest_entry));
const expectedPF = 1n | (11n << 8n) | (14n << 16n) | (1n << 24n) | (4n << 32n);
assert.equal(faultView.getBigUint64(faultFrame + fault.manifest.synchronous_fault_offset, true), expectedPF);
assert.equal(faultView.getBigUint64(faultFrame + fault.manifest.memory_fault_address_offset, true), BigInt(fault.manifest.fault_address));
assert.deepEqual(
  faultBytes.slice(faultOutput, faultOutput + 64),
  new Uint8Array(64).fill(0xa5),
  'a failed dead load must not reach the later low/high context-pair store',
);

console.log('real FEX IR → RA → Wasm broadcast emitter → Node passed (i256 scalar/i128 load, dead-result fault)');
