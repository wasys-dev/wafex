// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';

const [probePath, prefix] = process.argv.slice(2);
if (!probePath || !prefix) {
  console.error('usage: node context-pair-256-emitter.mjs <WasmIRProbe> <output-prefix>');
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

const generated = spawnSync(probePath, ['--context-pair-256', prefix], { encoding: 'utf8' });
if (generated.status !== 0) {
  process.stderr.write(generated.stdout);
  process.stderr.write(generated.stderr);
  process.exit(generated.status ?? 1);
}

const manifest = JSON.parse(fs.readFileSync(prefix + '.json', 'utf8'));
assert.equal(manifest.kind, 'synthetic-context-pair-256');
assert.equal(manifest.live_fpr_count, 4, 'the two i256 pairs must be simultaneously allocated to four FPRs');
assert.ok(manifest.spill_op_count > 0, 'the register-pressure portion must generate spill ops');
assert.ok(manifest.fill_op_count > 0, 'the register-pressure portion must generate fill ops');

const module = await WebAssembly.compile(fs.readFileSync(prefix + '.wasm'));
assert.deepEqual(WebAssembly.Module.imports(module), [
  { module: 'env', name: 'memory', kind: 'memory' },
], 'context-pair probe should need only the imported memory');
const memory = new WebAssembly.Memory({
  initial: 1n,
  maximum: 1n,
  address: 'i64',
  shared: true,
});
const { run } = new WebAssembly.Instance(module, { env: { memory } }).exports;
assert.equal(typeof run, 'function');

const statePointer = BigInt(manifest.state_pointer);
const frameSize = Number(manifest.frame_size);
const frameBase = Number(statePointer);
assert.ok(frameBase + frameSize < memory.buffer.byteLength, 'CpuStateFrame must fit in the test memory');
const bytes = new Uint8Array(memory.buffer);
const view = new DataView(memory.buffer);
bytes.fill(0, frameBase, frameBase + frameSize);
view.setUint32(frameBase + manifest.dispatch_budget_offset, 1, true);

const spillBase = BigInt(manifest.spill_value_base);
const spillStride = BigInt(manifest.spill_value_stride);
for (let index = 0; index < manifest.spill_value_count; ++index) {
  const offset = frameBase + manifest.spill_source_base + index * manifest.spill_source_stride;
  view.setBigUint64(offset, spillBase + BigInt(index) * spillStride, true);
}
function writePattern(offset, seed) {
  const pattern = Uint8Array.from({ length: 32 }, (_, index) => (seed + index * 29) & 0xff);
  bytes.set(pattern, frameBase + offset);
  return pattern;
}

const first256 = writePattern(manifest.source256_first, 0x17);
const second256 = writePattern(manifest.source256_second, 0xc3);
const source128 = Uint8Array.from({ length: 16 }, (_, index) => (0x51 + index * 11) & 0xff);
bytes.set(source128, frameBase + manifest.source128);

const reason = run(statePointer);
assert.equal(reason, 0n, 'synthetic context-pair block must exit with Continue');
assert.equal(
  view.getBigUint64(frameBase + manifest.rip_offset, true),
  BigInt(manifest.return_rip),
  'the block must execute through its exit instead of yielding on the dispatch budget',
);
assert.deepEqual(
  bytes.slice(frameBase + manifest.destination256_first, frameBase + manifest.destination256_first + 32),
  first256,
  'first i256 pair must preserve both low and high v128 halves',
);
assert.deepEqual(
  bytes.slice(frameBase + manifest.destination256_second, frameBase + manifest.destination256_second + 32),
  second256,
  'second i256 pair must preserve both low and high v128 halves while values are live',
);
assert.deepEqual(
  bytes.slice(frameBase + manifest.destination128, frameBase + manifest.destination128 + 16),
  source128,
  'existing i128 context-pair behavior must remain intact',
);
assert.equal(
  view.getBigUint64(frameBase + manifest.spill_destination, true),
  BigInt(manifest.spill_value),
  'spill/fill locals must remain correctly indexed after the new high-half locals',
);

console.log('real FEX IR → RA → Wasm context-pair emitter → Node execution passed (i256 low/high, i128 regression, spill/fill)');
