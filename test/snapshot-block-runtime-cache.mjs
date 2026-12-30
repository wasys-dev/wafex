// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {instantiateMemoryBlock} from '../runtime/snapshot-block.mjs';

const uleb = (value) => {
  const out = [];
  do {
    const byte = value & 0x7f;
    value >>>= 7;
    out.push(value ? byte | 0x80 : byte);
  } while (value);
  return out;
};
const sec = (id, payload) => [id, ...uleb(payload.length), ...payload];
const name = (value) => {
  const bytes = [...new TextEncoder().encode(value)];
  return [...uleb(bytes.length), ...bytes];
};

function makeBlock(helperName, helperType, runType, body) {
  const types = [helperType, runType].map((type) => [0x60, ...type]);
  const imports = [
    [...name('env'), ...name(helperName), 0x00, 0],
    // Shared memory64, minimum 1 page, maximum 64 pages. Keep memory last,
    // matching snapshot block import order.
    [...name('env'), ...name('memory'), 0x02, 0x07, 1, 64],
  ];
  return new WebAssembly.Module(new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    ...sec(1, [2, ...types[0], ...types[1]]),
    ...sec(2, [2, ...imports[0], ...imports[1]]),
    ...sec(3, [1, 1]),
    ...sec(7, [1, ...name('run'), 0x00, 1]),
    ...sec(10, [1, ...uleb(body.length), ...body]),
  ]));
}

const loadType = [3, 0x7e, 0x7e, 0x7f, 1, 0x7e];
const directLoad = makeBlock('WafexMemoryLoad', loadType, loadType, [
  0x00, // no locals
  0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0x10, 0x00, 0x0b,
]);
const fastLoadType = [6, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 2, 0x7e, 0x7f];
const fastLoadBlock = makeBlock('WafexFastMemLoad8', fastLoadType,
  [2, 0x7e, 0x7e, 1, 0x7e], [
    0x00, // no locals
    0x20, 0x00, 0x20, 0x01, 0x42, 0x00, 0x42, 0x00, 0x42, 0x00, 0x42, 0x00, 0x10, 0x00,
    0x1a, // drop the FastMem fault flag; leave the loaded i64 result
    0x0b,
  ]);

const memory = new WebAssembly.Memory({address: 'i64', shared: true, initial: 1n, maximum: 64n});
const makeRuntime = (value) => ({
  WafexMemoryLoad: () => value,
  WafexMemoryStore: () => {},
  WafexMemoryLoadVector: () => { throw new Error('unexpected vector fallback'); },
  WafexMemoryStoreVector: () => { throw new Error('unexpected vector fallback'); },
});
const runtimeA = makeRuntime(0x111n);
const runtimeB = makeRuntime(0x222n);
const options = {fast: true};
const directA = instantiateMemoryBlock(directLoad, memory, runtimeA, options);
const directB = instantiateMemoryBlock(directLoad, memory, runtimeB, options);
assert.equal(directA.exports.run(0n, 0n, 1), 0x111n);
assert.equal(directB.exports.run(0n, 0n, 1), 0x222n,
  'fast import cache must bind the requested runtime');

// A null page-cache pointer forces the generated FastMem helper through its
// WafexMemoryLoad fallback; use the same Memory with a different runtime to
// catch stale fallback imports in the second cache.
const hoistedOptions = {fast: true, hoistFastMem: true};
const hoistedA = instantiateMemoryBlock(fastLoadBlock, memory, runtimeA, hoistedOptions);
const hoistedB = instantiateMemoryBlock(fastLoadBlock, memory, runtimeB, hoistedOptions);
assert.equal(hoistedA.exports.run(0n, 4096n), 0x111n);
assert.equal(hoistedB.exports.run(0n, 4096n), 0x222n,
  'hoisted helper cache must bind the requested fallback runtime');

console.log(JSON.stringify({status: 'SNAPSHOT_BLOCK_RUNTIME_CACHE_PASS', direct: true, hoistedFallback: true}));
