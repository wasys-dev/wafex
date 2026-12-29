// SPDX-License-Identifier: MIT
// CI-only: require a rejected Pre-RA CIR trial to emit a frame-bound JIT.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';

const path = process.argv[2];
if (!path) throw Error('usage: node test/frame-entry-sb3.mjs reuse-compiler.wasm');
const compiler = createSnapshotCompiler(new WebAssembly.Module(readFileSync(path)), {
  dispatch: true, memoryProvider: 'external', externalProfile: 'general', mem32Table32: true,
});
const fallback = Buffer.from('0f31c3', 'hex'); // RDTSC; RET: not in either CIR exporter
const accepted = Buffer.from('488d44b708c3', 'hex'); // LEA; RET
const opts = {coldTrial: true, tailChaining: true, mem32Table32: true};
function extract(result, pc) {
  assert(result.block && !result.coldIR, 'expected a JIT fallback');
  assert.equal(compiler.preRAColdControl(5), 1n, 'missing frame certificate');
  const b = Buffer.from(result.block), off = b.length - 19;
  assert(off >= 8);
  assert.deepEqual([...b.subarray(off, off + 11)], [0, 17, 8, ...Buffer.from('wafex.fp')]);
  assert.equal(b.readBigUInt64LE(off + 11), pc);
  const body = b.subarray(0, off), mod = new WebAssembly.Module(body);
  assert(!WebAssembly.Module.imports(mod).some(x => x.kind === 'global'));
  return body;
}
try {
  compiler.preRAColdControl(2);
  assert.equal(compiler.preRAColdControl(1, 1n), 1n); // enable Pre-RA SB3
  assert.equal(compiler.preRAColdControl(6, 1n), 1n); // admit cold JIT
  assert.equal(compiler.preRAColdControl(8, 1n), 1n); // frame PC, independently of op 4
  const declines = compiler.preRAColdStats(1);
  const pc0 = 0x400000n, pc1 = 0x500000n;
  const first = extract(compiler.compile(pc0, fallback, 8, 32, opts), pc0);
  assert(compiler.preRAColdStats(1) > declines, 'fixture did not reject Pre-RA SB3');
  const second = extract(compiler.compile(pc1, fallback, 8, 32, opts), pc1);
  assert.deepEqual(first, second, 'cold fallback modules differ by entry PC');

  const cir = compiler.compile(pc0, accepted, 8, 32, opts);
  assert(cir.coldIR && !cir.block, 'expected CIR payload');
  assert.equal(compiler.preRAColdControl(5), 0n, 'CIR must not be certified');
  const probe = compiler.compile(pc0, fallback, 8, 32, {coldTrial: true, coldProbe: true});
  assert(probe.coldDeclined && !probe.block && !probe.coldIR, 'probe must decline');
  assert.equal(compiler.preRAColdControl(5), 0n, 'probe must not be certified');

  compiler.preRAColdControl(6, 0n);
  const noCold = compiler.compile(pc0, fallback, 8, 32, opts);
  assert(noCold.block && !noCold.coldIR);
  assert.equal(compiler.preRAColdControl(5), 0n, 'cold JIT requires op 6');

  compiler.preRAColdControl(6, 1n);
  const branch = compiler.compile(pc0, fallback, 8, 32,
    {multiblock: true, branchPage: true, tailChaining: true, mem32Table32: true});
  assert(branch.block || branch.needBranchPage !== undefined);
  assert.equal(compiler.preRAColdControl(5), 0n, 'branch-page must not be certified');
  console.log('frame-entry-sb3: cold fallback, CIR, probe and branch-page gates passed');
} finally {
  compiler.close();
}
