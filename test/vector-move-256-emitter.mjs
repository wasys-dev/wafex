// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';

const [probePath, outputPrefix] = process.argv.slice(2);
if (!probePath || !outputPrefix) {
  console.error('usage: node vector-move-256-emitter.mjs <WasmIRProbe> <output-prefix>');
  process.exit(2);
}
fs.mkdirSync(path.dirname(outputPrefix), { recursive: true });
for (const suffix of ['.wasm', '.json']) {
  try {
    fs.unlinkSync(outputPrefix + suffix);
  } catch (error) {
    if (error.code !== 'ENOENT') throw error;
  }
}

const generated = spawnSync(probePath, ['--vector-move-256', outputPrefix], { encoding: 'utf8' });
if (generated.status !== 0) {
  process.stderr.write(generated.stdout);
  process.stderr.write(generated.stderr);
  process.exit(generated.status ?? 1);
}

const manifest = JSON.parse(fs.readFileSync(outputPrefix + '.json', 'utf8'));
assert.equal(manifest.kind, 'synthetic-vector-move-256');
assert.equal(manifest.normal_x86_frontend_path, false, 'this synthetic probe is not a normal x86 frontend path');
assert.equal(manifest.extract_count, 1, 'pre-RA normalization must replace VExtractToGPR with the Wasm op');
assert.equal(manifest.legacy_extract_count, 0, 'the source width must be preserved before RA');
assert.equal(manifest.cast_count, 1);
assert.equal(manifest.splat_count, 1);
assert.equal(manifest.insert_gpr_count, 1);
assert.equal(manifest.insert_vector_count, 2);
assert.equal(manifest.duplicate_count, 1);
assert.equal(manifest.tied_alias_count, 2, 'the two dedicated insertion inputs should coalesce with their destinations');

const module = new WebAssembly.Module(fs.readFileSync(outputPrefix + '.wasm'));
assert.deepEqual(WebAssembly.Module.imports(module), [
  { module: 'env', name: 'memory', kind: 'memory' },
], 'the synthetic vector-transfer module should only import linear memory');
const memory = new WebAssembly.Memory({ initial: 1n, maximum: 1n, address: 'i64', shared: true });
const { run } = new WebAssembly.Instance(module, { env: { memory } }).exports;
assert.equal(typeof run, 'function');

const frameBase = Number(manifest.state_pointer);
const frameEnd = frameBase + manifest.frame_size;
assert.ok(frameEnd < memory.buffer.byteLength, 'CpuStateFrame must fit in the probe memory');
const bytes = new Uint8Array(memory.buffer);
const view = new DataView(memory.buffer);
bytes.fill(0, frameBase, frameEnd);
view.setUint32(frameBase + manifest.dispatch_budget_offset, 1, true);

function pattern(size, seed, stride) {
  return Uint8Array.from({ length: size }, (_, index) => (seed + index * stride) & 0xff);
}
function writeVector(offset, value) {
  bytes.set(value, frameBase + offset);
}
function replaceLane(vector, lane, value) {
  const result = vector.slice();
  result.set(value, lane * 8);
  return result;
}
function checkVector(offset, expected, message) {
  assert.deepEqual(bytes.slice(frameBase + offset, frameBase + offset + 32), expected, message);
}

const sourceA = pattern(32, 0x31, 37);
const sourceB = pattern(32, 0xd7, 9).map((value, index) => (0xd7 - index * 9) & 0xff);
const gprInsertInput = pattern(32, 0x62, 13);
const aliasInsertInput = pattern(32, 0xb3, 17);
writeVector(manifest.source_pair, sourceA);
writeVector(manifest.source_pair + 32, sourceB);
writeVector(manifest.source_pair + 64, gprInsertInput);
writeVector(manifest.source_pair + 96, aliasInsertInput);

const extracted = new DataView(sourceA.buffer, sourceA.byteOffset, sourceA.byteLength).getBigUint64(24, true);
const expectedCast = new Uint8Array(32);
new DataView(expectedCast.buffer).setUint32(0, Number(extracted & 0xffff_ffffn), true);
const expectedSplat = Uint8Array.from({ length: 32 }, (_, index) => index % 2 === 0 ? 0xc3 : 0x5a);
const expectedInsertGPR = replaceLane(gprInsertInput, 2, Uint8Array.from({ length: 8 }, (_, i) => Number((0x1122334455667788n >> BigInt(i * 8)) & 0xffn)));
const expectedInsertVector = replaceLane(sourceA, 1, sourceB.slice(24, 32));
const expectedAliasInsert = replaceLane(aliasInsertInput, 3, aliasInsertInput.slice(0, 8));
const repeatedLane = Uint8Array.from({ length: 32 }, (_, index) => sourceA[24 + (index % 8)]);

assert.equal(run(BigInt(manifest.state_pointer)), 0n, 'synthetic vector-transfer block should exit with Continue');
assert.equal(view.getBigUint64(frameBase + manifest.rip_offset, true), BigInt(manifest.return_rip));
assert.equal(view.getBigUint64(frameBase + manifest.extract_output, true), extracted, 'VExtractToGPR must select the high v128 lane');
checkVector(manifest.output_pair_0, expectedCast, 'VCastFromGPR must clear all bits above the cast element');
checkVector(manifest.output_pair_0 + 32, expectedSplat, 'VDupFromGPR must splat across both 128-bit halves');
checkVector(manifest.output_pair_1, expectedInsertGPR, 'VInsGPR must update only the selected high-half lane');
checkVector(manifest.output_pair_1 + 32, expectedInsertVector, 'VInsElement must copy a high-half source lane across halves');
checkVector(manifest.output_pair_2, expectedAliasInsert, 'in-place VInsElement must snapshot the aliased source before writes');
checkVector(manifest.output_pair_2 + 32, repeatedLane, 'VDupElement must broadcast a lane from the high half');

console.log('real FEX IR → RA → Wasm vector-move emitter → Node execution passed (i256 low/high, insert alias, zero extension)');
