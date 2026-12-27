// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../../runtime/snapshot-compiler.mjs';
import {runCirCases} from './execute.mjs';

const [normalPath, trialPath, interpreterPath] = process.argv.slice(2);
const load = path => new WebAssembly.Module(readFileSync(path));
assert(!WebAssembly.Module.exports(load(normalPath)).some(e => e.name==='WafexTryColdSnapshot'));
const compiler = createSnapshotCompiler(load(trialPath), {
  dispatch:true, memoryProvider:'external', externalProfile:'general', mem32Table32:true,
});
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
  const report = runCirCases(readFileSync(interpreterPath), cases);
  console.log('CIR_WASM_EXECUTED', JSON.stringify(report, (_,v) => typeof v==='bigint'?String(v):v));
} finally {
  compiler.close();
}
