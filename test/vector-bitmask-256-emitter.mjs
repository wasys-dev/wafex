// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';

const [probePath, prefix] = process.argv.slice(2);
if (!probePath || !prefix) {
  console.error('usage: node vector-bitmask-256-emitter.mjs <WasmIRProbe> <output-prefix>');
  process.exit(2);
}
fs.mkdirSync(path.dirname(prefix), { recursive: true });
for (const suffix of ['.wasm', '.json']) {
  try {
    fs.unlinkSync(prefix + suffix);
  } catch (error) {
    if (error.code !== 'ENOENT') throw error;
  }
}

// The main WasmIRProbe dispatcher can wire this isolated source as
// --vector-bitmask-256 without putting this test into its shared main file.
const generated = spawnSync(probePath, ['--vector-bitmask-256', prefix], { encoding: 'utf8' });
if (generated.status !== 0) {
  process.stderr.write(generated.stdout);
  process.stderr.write(generated.stderr);
  process.exit(generated.status ?? 1);
}

const manifest = JSON.parse(fs.readFileSync(prefix + '.json', 'utf8'));
assert.equal(manifest.kind, 'synthetic-vsignbitmask-256');
assert.equal(manifest.normal_x86_frontend_path, false,
  'this focused probe directly constructs validated IR; the AVX2 ELF fixture covers normal decode when enabled');
assert.deepEqual(manifest.lane_bytes, [1, 2, 4, 8]);
const wasm = await WebAssembly.compile(fs.readFileSync(prefix + '.wasm'));
assert.deepEqual(WebAssembly.Module.imports(wasm), [
  { module: 'env', name: 'memory', kind: 'memory' },
], 'bitmask probe should need only imported memory');

const memory = new WebAssembly.Memory({ initial: 1n, maximum: 1n, address: 'i64', shared: true });
const { run } = new WebAssembly.Instance(wasm, { env: { memory } }).exports;
assert.equal(typeof run, 'function');
const state = BigInt(manifest.state_pointer);
const frame = Number(state);
const frameSize = Number(manifest.frame_size);
assert.ok(frame + frameSize < memory.buffer.byteLength, 'CpuStateFrame must fit in the test memory');
const bytes = new Uint8Array(memory.buffer);
const view = new DataView(memory.buffer);
bytes.fill(0, frame, frame + frameSize);
view.setUint32(frame + manifest.dispatch_budget_offset, 1, true);

const sourceA = new Uint8Array(64);
const byteSigns = 0xA5C39E61;
for (let lane = 0; lane < 32; ++lane) sourceA[lane] = (byteSigns >>> lane) & 1 ? 0x80 : 0x7f;
const sourceB = new Uint8Array(64);
const dwordSigns = 0x6d;
for (let lane = 0; lane < 8; ++lane) {
  sourceB[lane * 4] = 0x35;
  sourceB[lane * 4 + 1] = 0x6a;
  sourceB[lane * 4 + 2] = 0x19;
  sourceB[lane * 4 + 3] = (dwordSigns >>> lane) & 1 ? 0x80 : 0x7f;
}
bytes.set(sourceA, frame + manifest.source_a);
bytes.set(sourceB, frame + manifest.source_b);

function signMask(input, laneBytes) {
  let mask = 0;
  for (let lane = 0; lane < 32 / laneBytes; ++lane) {
    if (input[lane * laneBytes + laneBytes - 1] & 0x80) mask = (mask | (1 << lane)) >>> 0;
  }
  return mask >>> 0;
}

const expected = [signMask(sourceA, 1), signMask(sourceA, 2), signMask(sourceB, 4), signMask(sourceB, 8)];
assert.notEqual(expected[0] & 0xffff, 0, 'byte mask must exercise low lanes');
assert.notEqual(expected[0] >>> 16, 0, 'byte mask must exercise high lanes');
assert.notEqual(expected[1] & 0xff, 0, 'word mask must exercise low lanes');
assert.notEqual(expected[1] >>> 8, 0, 'word mask must exercise high lanes');
assert.notEqual(expected[2] & 0xf, 0, 'dword mask must exercise low lanes');
assert.notEqual(expected[2] >>> 4, 0, 'dword mask must exercise high lanes');
assert.notEqual(expected[3] & 0x3, 0, 'qword mask must exercise low lanes');
assert.notEqual(expected[3] >>> 2, 0, 'qword mask must exercise high lanes');

const reason = run(state);
assert.equal(reason, 0n, 'synthetic i256 VSignBitMask block must exit with Continue');
assert.equal(view.getBigUint64(frame + manifest.rip_offset, true), BigInt(manifest.return_rip),
  'the block must execute through its exit');
for (let index = 0; index < expected.length; ++index) {
  assert.equal(view.getUint32(frame + manifest.outputs[index], true), expected[index],
    `i256 VSignBitMask lane width ${manifest.lane_bytes[index]} must include both v128 halves`);
}

console.log('synthetic FEX IR → RA → Wasm VSignBitMask probe passed (i256 byte/word/dword/qword lanes)');
