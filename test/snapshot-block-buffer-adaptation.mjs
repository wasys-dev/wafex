// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {adaptMemoryBlock} from '../runtime/snapshot-block.mjs';

const uleb = (value) => {
  const bytes = [];
  do {
    const byte = value & 0x7f;
    value >>>= 7;
    bytes.push(value ? byte | 0x80 : byte);
  } while (value);
  return bytes;
};
const section = (id, payload) => [id, ...uleb(payload.length), ...payload];

// A valid module with the shared memory64 import descriptor expected by the
// snapshot compiler: env.memory, min 1 page, max 4 pages.
const wasm = new Uint8Array([
  0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
  ...section(1, [1, 0x60, 0, 0]),
  ...section(2, [1, 3, 0x65, 0x6e, 0x76, 6, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79,
    0x02, 0x07, 1, 4]),
]);
assert.equal(WebAssembly.validate(wasm), true);

const backing = Buffer.alloc(wasm.length + 11, 0xa5);
backing.set(wasm, 5);
const input = backing.subarray(5, 5 + wasm.length);
assert.notEqual(input.byteOffset, backing.byteOffset, 'input must be a nonzero-offset Buffer view');
const flagsOffset = input.length - 3;
assert.equal(input[flagsOffset], 0x07);

const unshared = adaptMemoryBlock(input, 4, false);
assert.equal(unshared[flagsOffset], 0x05, 'adapted descriptor must be unshared');
assert.equal(input[flagsOffset], 0x07, 'adaptation must leave the caller buffer shared');
assert.notEqual(unshared, input);
assert.equal(WebAssembly.validate(unshared), true);

const shared = adaptMemoryBlock(input, 4, true);
assert.strictEqual(shared, input, 'shared fast path returns the original buffer');
assert.equal(input[flagsOffset], 0x07);
assert.equal(WebAssembly.validate(shared), true);

assert.throws(() => adaptMemoryBlock(input, -1, true), RangeError, 'negative pages must throw instead of looping in uleb');
assert.throws(() => adaptMemoryBlock(input, Number.NaN, true), RangeError, 'NaN pages must throw');
assert.throws(() => adaptMemoryBlock(input, 1.5, true), RangeError, 'non-integer pages must throw');

const badSectionLen = new Uint8Array([
  0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
  1, 0x80, 0x80, 0x80, 0x80, 0x70, // shift=28 with upper bits set (> uint32 max)
]);
assert.throws(() => adaptMemoryBlock(badSectionLen, 4, true), /invalid section length/);

console.log(JSON.stringify({status: 'SNAPSHOT_BLOCK_BUFFER_ADAPTATION_PASS', inputView: 'Buffer.subarray', sharedZeroCopy: true}));
