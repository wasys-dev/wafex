// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../../runtime/snapshot-compiler.mjs';
import {runCirCases} from './execute.mjs';

const [normalPath, preraPath, interpreterPath] = process.argv.slice(2);
const load = path => new WebAssembly.Module(readFileSync(path));
assert(!WebAssembly.Module.exports(load(normalPath)).some(e => e.name === 'WafexTryColdSnapshot'));
assert(!WebAssembly.Module.exports(load(normalPath)).some(e => e.name === 'WafexProbeColdSnapshot'));
assert(!WebAssembly.Module.exports(load(normalPath)).some(e => e.name === 'WafexProbeReadOnlyColdSnapshot'));
assert(WebAssembly.Module.exports(load(preraPath)).some(e => e.name === 'WafexTryColdSnapshot'),
  'prera compiler is missing WafexTryColdSnapshot');
assert(WebAssembly.Module.exports(load(preraPath)).some(e => e.name === 'WafexProbeColdSnapshot'),
  'prera compiler is missing WafexProbeColdSnapshot');

const compiler = createSnapshotCompiler(load(preraPath), {
  dispatch: true, memoryProvider: 'external', externalProfile: 'general', mem32Table32: true,
});

const fixtures = [
  ['add', 0x400000n, '4889d84801c8c3', 3],
  ['lea', 0x400040n, '488d44b708c3', 2],
  ['shl', 0x400080n, '4889d848d3e0c3', 3],
];

try {
  let executedInsns = 0;
  const cases = fixtures.map(([name, pc, hex, count]) => {
    const r = compiler.compile(pc, Buffer.from(hex, 'hex'), 8, 8192, {coldTrial: true});
    assert(r.coldIR && !r.block, 'no Pre-RA CIR for ' + name);
    assert.equal(r.telemetry.decoded, count);
    assert.equal(r.telemetry.postRA, true);
    const magic = r.coldIR.toString('ascii', 0, 4);
    assert(magic === 'CIR3' || magic === 'CIR4', 'bad magic ' + magic);
    const longer = compiler.compile(pc, Buffer.from(hex + '90'.repeat(64), 'hex'), 8, 8192, {coldTrial: true});
    assert.deepEqual(longer.coldIR, r.coldIR);
    assert.equal(compiler.getLastDecodedBytes(), hex.length / 2);
    const hot = compiler.compile(pc, Buffer.from(hex, 'hex'), 8, 8192, {coldTrial: false});
    assert(!hot.coldIR && WebAssembly.validate(hot.block), 'hot JIT fallback failed for ' + name);
    executedInsns += count;
    console.log('PRERA_CIR_EXPORT', name, magic, r.coldIR.length, JSON.stringify(r.telemetry));
    return {name, pc, blob: r.coldIR};
  });

  // Read-only store decline + clean state reset.
  const storePc = 0x4000c0n;
  const storeBytes = Buffer.from('488907c3', 'hex');
  const roDecl = compiler.compile(storePc, storeBytes, 2, 8192,
    {coldTrial: true, coldProbe: true, coldReadOnly: true});
  assert.equal(roDecl.coldDeclined, true);
  assert.equal(roDecl.rejectReason, 'memory_write_unavailable');
  const storeOk = compiler.compile(storePc, storeBytes, 2, 8192,
    {coldTrial: true, coldProbe: true});
  assert(storeOk.coldIR && !storeOk.block, 'ordinary store after RO decline failed');

  // Named vector table export via Pre-RA.
  const vec = compiler.compile(0x400180n, Buffer.from('660f3adfc11bc3', 'hex'), 2, 8192,
    {coldTrial: true, coldProbe: true});
  assert(vec.coldIR && !vec.block, 'Pre-RA vector export declined: ' + vec.rejectReason + '/' + vec.rejectOpName);

  // Unexportable >256B block: probe declines (status 7), legacy falls back to JIT Wasm.
  const unexportable = Buffer.from('48b88877665544332211'.repeat(26) + 'c3', 'hex');
  const declined = compiler.compile(0x400100n, unexportable, 27, 8192,
    {coldTrial: true, coldProbe: true});
  assert.equal(declined.coldDeclined, true);
  const fallback = compiler.compile(0x400100n, unexportable, 27, 8192, {coldTrial: true});
  assert(fallback.block && !fallback.coldIR && WebAssembly.validate(fallback.block));
  assert.equal(fallback.coldDeclined, true, 'single-call cold fallback missing decline reason');
  assert(typeof fallback.rejectReason === 'string' && fallback.rejectReason.length > 0);

  // Page boundary NeedPage wins over cold decline.
  const pageBnd = compiler.compile(0x400fffn, Uint8Array.of(0x48), 1, 8192,
    {coldTrial: true, coldProbe: true});
  assert.deepEqual(pageBnd, {needPage: 0x401000n});

  // Execute real Pre-RA CIR3/CIR4 inside cir-execute.wasm.
  const execSummary = runCirCases(readFileSync(interpreterPath), cases);
  assert.equal(execSummary.runs.length, 5);
  console.log('[PASS] H3 W527 PreRASnapshotCompilerE2E:',
    JSON.stringify({cases: cases.length, executedInsns, vecBytes: vec.coldIR.length,
      storeBytes: storeOk.coldIR.length, roDecl: roDecl.rejectReason,
      jitFallbackBytes: fallback.block.length}));
} finally {
  compiler.close();
}
