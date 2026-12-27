// SPDX-License-Identifier: MIT
// Usage: node test/snapshot-session.mjs /path/to/compiler.wasm
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';

const module = new WebAssembly.Module(readFileSync(process.argv[2]));
const session = createSnapshotCompiler(module, {dispatch:true});
const pc = 0x401000n;
const expected = [];
const heaps = new Set();
const inputs = ['b8010000000f05','b8270000000f05'].map(x=>Buffer.from(x,'hex'));
for (let i=0; i<128; ++i) {
  const {block,telemetry} = session.compile(pc,inputs[i%2],32,4096);
  assert.equal(telemetry.request,i+1);
  assert.equal(telemetry.decoded,2);
  if (i<2) expected.push(block);
  else assert.deepEqual(block,expected[i%2]);
  heaps.add(telemetry.compilerLinearBytes);
}
assert.notDeepEqual(expected[0],expected[1]);
assert.equal(heaps.size,1,'compiler memory grew after the first block');
session.close();
assert.throws(()=>session.compile(pc,inputs[0],32,4096));
console.log(JSON.stringify({requests:128,compilerLinearBytes:[...heaps][0]}));
