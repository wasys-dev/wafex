// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import test from 'node:test';
import {createBoundedInstanceReuse} from '../runtime/instance-reuse.mjs';

const uleb = n => n < 128 ? [n] : [(n & 127) | 128, ...uleb(n >>> 7)];
const section = (id, data) => [id, ...uleb(data.length), ...data];
const repeat = (n, data) => Array.from({length:n}, () => data).flat();

// Imported functions shift the reset export index. Vector counts of 127
// cross a LEB boundary at promotion. Custom sections must survive intact.
function block(count, functions) {
  const init = [0x42,128,128,128,128,16];
  const body = [0, 0x10, 0, 0x42, 0]; // call Wafex, then check each cell
  for (let i = 0; i < count; ++i)
    body.push(0x23,i,...init,0x85,0x84,0x42,1,0x24,i);
  body.push(11);
  return Uint8Array.from([
    0,97,115,109,1,0,0,0,
    ...section(1, [functions,96,0,1,126,...repeat(functions - 1, [96,0,0])]),
    ...section(2, [2,3,101,110,118,5,87,97,102,101,120,0,1,
                    3,101,110,118,6,109,101,109,111,114,121,2,0,1]),
    ...section(3, [functions,0,...repeat(functions - 1, [1])]),
    ...section(6, [count,...repeat(count, [126,1,...init,11])]),
    ...section(7, [1,3,114,117,110,0,1]),
    ...section(0, [1,120,42]),
    ...section(10, [functions,...uleb(body.length),...body,...repeat(functions - 1, [2,0,11])]),
  ]);
}

for (const [count, functions] of [[1,2], [10,2], [32,127]]) {
  test(`reset ${count} cells on reuse with ${functions} defined functions`, () => {
    const bytes = block(count, functions);
    const original = bytes.slice();
    const module = new WebAssembly.Module(bytes);
    const pool = createBoundedInstanceReuse({resetMIC:true});
    let calls = 0, instances = 0;
    const env = {memory:new WebAssembly.Memory({initial:1}), Wafex() { ++calls; }};
    function bind(compiled) {
      ++instances;
      assert.deepEqual(new Uint8Array(WebAssembly.Module.customSections(compiled, 'x')[0]),
                       Uint8Array.of(42));
      return new WebAssembly.Instance(compiled, {env});
    }
    for (let i = 0; i < 16; ++i) {
      const instance = pool.acquire(module, bytes, false, bind, i === 0);
      assert.equal(instance.exports.run(), 0n);
      assert.equal(instance.exports.run(), 0x100000001n);
      if (i >= 3) assert.deepEqual(Object.keys(instance.exports), ['run', 'r']);
      pool.release(module, instance);
    }
    assert.equal(instances, 4);
    assert.equal(calls, 32);
    assert.equal(pool.snapshot().micResetHits, 12);
    assert.deepEqual(bytes, original);
    pool.clear();
  });
}
