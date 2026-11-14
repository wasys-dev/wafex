// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';

const [probePath, prefix] = process.argv.slice(2);
if (!probePath || !prefix) {
  console.error('usage: node vector-shift-immediate-256-emitter.mjs <WasmIRProbe> <output-prefix>');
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

// This focused source is wired by the shared WasmIRProbe main as
// --vector-shift-immediate-256; it directly constructs validated FEX IR.
const generated = spawnSync(probePath, ['--vector-shift-immediate-256', prefix], { encoding: 'utf8' });
if (generated.status !== 0) {
  process.stderr.write(generated.stdout);
  process.stderr.write(generated.stderr);
  process.exit(generated.status ?? 1);
}

const manifest = JSON.parse(fs.readFileSync(prefix + '.json', 'utf8'));
assert.equal(manifest.kind, 'synthetic-vector-shift-immediate-256');
assert.equal(manifest.normal_x86_frontend_path, false);
assert.equal(manifest.cases.length, 12);
const wasm = await WebAssembly.compile(fs.readFileSync(prefix + '.wasm'));
assert.deepEqual(WebAssembly.Module.imports(wasm), [
  { module: 'env', name: 'memory', kind: 'memory' },
], 'shift probe should need only imported memory');

const memory = new WebAssembly.Memory({ initial: 1n, maximum: 1n, address: 'i64', shared: true });
const { run } = new WebAssembly.Instance(wasm, { env: { memory } }).exports;
assert.equal(typeof run, 'function');
const state = BigInt(manifest.state_pointer);
const frame = Number(state);
const frameSize = Number(manifest.frame_size);
assert.ok(frame + frameSize < memory.buffer.byteLength, 'CpuStateFrame must fit in probe memory');
const bytes = new Uint8Array(memory.buffer);
const view = new DataView(memory.buffer);
bytes.fill(0, frame, frame + frameSize);
view.setUint32(frame + manifest.dispatch_budget_offset, 1, true);

const input = new Uint8Array(32);
for (let index = 0; index < input.length; ++index) input[index] = (0x91 + index * 67) & 0xff;
bytes.set(input, frame + manifest.source_offset);

function readLane(data, laneBytes, lane) {
  let value = 0n;
  const offset = lane * laneBytes;
  for (let byte = 0; byte < laneBytes; ++byte) value |= BigInt(data[offset + byte]) << BigInt(byte * 8);
  return value;
}

function shiftLane(value, laneBytes, shift, kind) {
  const width = BigInt(laneBytes * 8);
  const mask = (1n << width) - 1n;
  if (kind === 'left') return shift >= Number(width) ? 0n : (value << BigInt(shift)) & mask;
  if (kind === 'logical-right') return shift >= Number(width) ? 0n : value >> BigInt(shift);
  const sign = 1n << (width - 1n);
  const signed = (value & sign) !== 0n ? value - (1n << width) : value;
  const normalized = Math.min(shift, Number(width) - 1);
  return (signed >> BigInt(normalized)) & mask;
}

for (const test of manifest.cases) {
  const laneBytes = test.lane_bytes;
  const laneCount = 32 / laneBytes;
  const lowExpected = shiftLane(readLane(input, laneBytes, 0), laneBytes, test.shift, test.kind);
  const highExpected = shiftLane(readLane(input, laneBytes, laneCount - 1), laneBytes, test.shift, test.kind);
  assert.equal(view.getBigUint64(frame + test.low_output, true), lowExpected, `${test.name} low-half lane`);
  assert.equal(view.getBigUint64(frame + test.high_output, true), highExpected, `${test.name} high-half lane`);
}

console.log('synthetic FEX IR → RA → Wasm immediate shifts passed (i256 lanes and saturation boundaries)');
