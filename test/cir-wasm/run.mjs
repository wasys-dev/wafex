// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../../runtime/snapshot-compiler.mjs';
import {runCirCases} from './execute.mjs';

const [normalPath, trialPath, interpreterPath] = process.argv.slice(2);
const load = path => new WebAssembly.Module(readFileSync(path));
assert(!WebAssembly.Module.exports(load(normalPath)).some(e => e.name==='WafexTryColdSnapshot'));
assert(!WebAssembly.Module.exports(load(normalPath)).some(e => e.name==='WafexProbeColdSnapshot'));
assert(!WebAssembly.Module.exports(load(normalPath)).some(e => e.name==='WafexProbeReadOnlyColdSnapshot'));
assert(WebAssembly.Module.exports(load(trialPath)).some(e => e.name==='WafexProbeColdSnapshot'),
  'experimental compiler is missing WafexProbeColdSnapshot');
assert(WebAssembly.Module.exports(load(trialPath)).some(e => e.name==='WafexProbeReadOnlyColdSnapshot'),
  'experimental compiler is missing WafexProbeReadOnlyColdSnapshot');
assert(!WebAssembly.Module.exports(load(normalPath)).some(e => e.name==='WafexGetCirRelocationMaskV1'));
let trial;
const compiler = createSnapshotCompiler(load(trialPath), {
  onReady(e) { trial = e; },
  dispatch:true, memoryProvider:'external', externalProfile:'general', mem32Table32:true,
});
assert.equal(trial.WafexGetCirRelocationMaskV1(), 0);
const fixtures = [
  ['add', 0x400000n, '4889d84801c8c3', 3],
  ['lea', 0x400040n, '488d44b708c3', 2],
  ['shl', 0x400080n, '4889d848d3e0c3', 3],
];
const encode = (pc, hex, coldTrial) =>
  compiler.compile(pc, Buffer.from(hex, 'hex'), 8, 8192, {coldTrial});
try {
  const cases = fixtures.map(([name,pc,hex,count]) => {
    const result = encode(pc, hex, true);
    assert(result.coldIR && !result.block, 'no post-RA CIR for ' + name);
    assert.equal(result.telemetry.decoded, count);
    assert.equal(result.telemetry.postRA, true);
    console.log('CIR_POST_RA', name, JSON.stringify(result.telemetry));
    // Real executable snapshots include more bytes than the decoded block.
    // Page authorization must use exactly the prefix the decoder consumed.
    const longer = encode(pc, hex+'90'.repeat(64), true);
    assert.deepEqual(longer.coldIR, result.coldIR);
    assert.equal(compiler.getLastDecodedBytes(), hex.length / 2);
    const other = encode(pc, hex, false);
    assert(!other.coldIR && WebAssembly.validate(other.block));
    assert.equal(other.telemetry.decoded, count);
    return {name, pc, blob:result.coldIR};
  });

  // This lowering reads FEX's named vector table. The native unit sets up
  // its own frame, so also exercise the actual snapshot compiler entry.
  const vectorBytes = Buffer.from('660f3adfc11bc3', 'hex');
  const vector = compiler.compile(0x400180n, vectorBytes, 2, 8192,
    {coldTrial:true,coldProbe:true});
  assert(vector.coldIR && !vector.block,
    'named vector export: ' + vector.rejectReason + '/' + vector.rejectOpName);
  assert.equal(vector.telemetry.decoded, 2);
  assert.equal(vector.telemetry.postRA, true);
  console.log('CIR_NAMED_VECTOR_EXPORT', vector.coldIR.length);

  const acceptedProbe = compiler.compile(fixtures[0][1], Buffer.from(fixtures[0][2], 'hex'), 8, 8192,
    {coldTrial:true,coldProbe:true});
  assert(acceptedProbe.coldIR && !acceptedProbe.block, 'successful cold probe did not return CIR');

  const storePc = 0x4000c0n;
  const storeBytes = Buffer.from('488907c3', 'hex'); // mov [rdi], rax; ret
  const ordinaryStoreProbe = compiler.compile(storePc, storeBytes, 2, 8192,
    {coldTrial:true,coldProbe:true});
  assert(ordinaryStoreProbe.coldIR && !ordinaryStoreProbe.block,
    'ordinary probe should still export CIR containing a store');
  assert.throws(() => compiler.compile(storePc, storeBytes, 2, 8192,
    {coldTrial:true,coldReadOnly:true}), /coldReadOnly requires coldProbe:true/);
  const readOnlyStoreProbe = compiler.compile(storePc, storeBytes, 2, 8192,
    {coldTrial:true,coldProbe:true,coldReadOnly:true});
  assert.equal(readOnlyStoreProbe.coldDeclined, true,
    'read-only cold probe should decline a block containing a store');
  assert.equal(readOnlyStoreProbe.rejectReason, 'memory_write_unavailable');
  const ordinaryStoreProbeAfter = compiler.compile(storePc, storeBytes, 2, 8192,
    {coldTrial:true,coldProbe:true});
  assert(ordinaryStoreProbeAfter.coldIR && !ordinaryStoreProbeAfter.block,
    'read-only probe state must reset before the next ordinary probe');
  console.log('CIR_READONLY_STORE_PROBE_OK', JSON.stringify({
    ordinaryDecoded:ordinaryStoreProbe.telemetry.decoded,
    declined:readOnlyStoreProbe.rejectReason,
    ordinaryAfterDecoded:ordinaryStoreProbeAfter.telemetry.decoded,
  }));

  assert.throws(() => compiler.compile(0x400100n, Uint8Array.of(0x90), 1, 8192, {coldProbe:true}),
    /coldProbe requires coldTrial:true/);

  // Stay within the 32-instruction ExternalMM limit, but exceed the
  // 256-byte sidecar extent with 26 movabs instructions and a return.
  const unexportable = Buffer.from('48b88877665544332211'.repeat(26) + 'c3', 'hex');
  const declined = compiler.compile(0x400100n, unexportable, 27, 8192,
    {coldTrial:true,coldProbe:true});
  assert.equal(declined.coldDeclined, true, 'cold probe should decline without a Wasm module');
  assert.match(declined.rejectReason, /^[A-Za-z0-9_]{1,47}$/, 'decline reason must be a short identifier');
  assert.match(declined.rejectOpName, /^[A-Za-z0-9_]{0,47}$/, 'decline op must be a short identifier');
  const legacyFallback = compiler.compile(0x400100n, unexportable, 27, 8192, {coldTrial:true});
  assert(legacyFallback.block && !legacyFallback.coldIR && WebAssembly.validate(legacyFallback.block),
    'legacy cold trial must still fall back to single-block JIT Wasm');
  assert.equal(legacyFallback.telemetry.decoded, 27);

  const pageBoundary = compiler.compile(0x400fffn, Uint8Array.of(0x48), 1, 8192,
    {coldTrial:true,coldProbe:true});
  assert.deepEqual(pageBoundary, {needPage:0x401000n}, 'NeedPage must win over cold-probe decline');
  assert.equal(trial.WafexGetCirRelocationMaskV1(), 0);
  for (const hex of ['4889d8', '488b03', '488d0413', 'eb12', '7408', '488d0511000000']) {
    const input = Uint8Array.from(Buffer.from(hex, 'hex'));
    const compile = pc => compiler.compile(pc, input, 1, 8192, {coldTrial:true,coldProbe:true});
    const a = compile(0x401010n);
    const mask = trial.WafexGetCirRelocationMaskV1();
    console.log('CIR relocation proof', hex, mask);
    if (hex === 'eb12' || hex === '7408') assert.equal(mask, 7);
    if (hex === '488d0511000000') assert.equal(mask, 0);
    if (!mask) continue;
    assert([3,7].includes(mask));
    const expected = Buffer.from(a.coldIR);
    for (let i=0;i<3;i++) if (mask & (1<<i)) {
      const off = 8 + 8*i;
      expected.writeBigUInt64LE(expected.readBigUInt64LE(off) + 0x200000n, off);
    }
    const b = compile(0x601010n);
    assert.equal(trial.WafexGetCirRelocationMaskV1(), mask);
    assert.deepEqual(Buffer.from(b.coldIR), expected);
  }

  // PostRA proof must not leak into a subsequent real Pre-RA short circuit.
  // Check the converse as well: PostRA remains available after the trial.
  const postBytes = Uint8Array.of(0xeb, 0x12);
  const post = compiler.compile(0x401010n, postBytes, 1, 8192, {coldTrial:true,coldProbe:true});
  assert(post.coldIR && post.telemetry.postRA);
  assert.equal(trial.WafexGetCirRelocationMaskV1(), 7);
  assert.equal(compiler.preRAColdControl(1, 1n), 1n);
  compiler.preRAColdControl(2, 0n);
  const pre = compiler.compile(0x402000n, Uint8Array.of(0x48, 0x89, 0xf8,
    0x48, 0x89, 0xf1, 0xeb, 0x20), 8, 8192, {coldTrial:true,coldProbe:true});
  assert(pre.coldIR && !pre.block, 'expected a real Pre-RA CIR short circuit');
  assert.equal(compiler.preRAColdStats(0), 1n, 'Pre-RA export must hit');
  assert.equal(compiler.preRAColdStats(2), 0n, 'Pre-RA export must skip RA');
  assert.equal(trial.WafexGetCirRelocationMaskV1(), 0, 'Pre-RA has no relocation proof');
  compiler.preRAColdControl(1, 0n);
  const postAgain = compiler.compile(0x401010n, postBytes, 1, 8192, {coldTrial:true,coldProbe:true});
  assert.deepEqual(postAgain.coldIR, post.coldIR);
  assert.equal(trial.WafexGetCirRelocationMaskV1(), 7);
  const needPageAfterProof = compiler.compile(0x410fffn, Uint8Array.of(0x48), 1, 8192,
    {coldTrial:true,coldProbe:true});
  assert.deepEqual(needPageAfterProof, {needPage:0x411000n});
  assert.equal(trial.WafexGetCirRelocationMaskV1(), 0, 'NeedPage has no relocation proof');

  // Only the Wasm-target FEX dispatcher emits the aligned-vector guard.
  // Check both the exported stream and its execution on a real Wasm engine.
  const edges = [
    ['movaps', '0f2807c3'],
    ['movdqa', '660f6f07c3'],
    ['div64', '48f7f1c3', 64],
    ['div32', 'f7f1c3', 32],
  ].map(([name,hex,bits], index) => {
    const pc = 0x408000n + BigInt(index * 64);
    const r = compiler.compile(pc, Buffer.from(hex, 'hex'), 8, 8192,
      {coldTrial:true, coldProbe:true, coldReadOnly:true});
    assert(r.coldIR && !r.block, name + ' declined: ' + r.rejectReason + '/' + r.rejectOpName);
    // SnapshotLimit isolates faulting instructions before the trailing RET.
    assert.equal(r.telemetry.decoded, 1, name);
    assert.equal(compiler.getLastDecodedBytes(), hex.length / 2 - 1, name);
    assert.equal(r.telemetry.postRA, true);
    return {name, pc, bits, bytes:hex.length / 2 - 1, blob:r.coldIR};
  });
  const report = runCirCases(readFileSync(interpreterPath), cases, edges);
  console.log('CIR_WASM_EXECUTED', JSON.stringify(report, (_,v) => typeof v==='bigint'?String(v):v));
} finally {
  compiler.close();
}
