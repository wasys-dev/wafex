// SPDX-License-Identifier: MIT
// Raw Node acceptance for the table64/shared-memory64 modules emitted by the
// native CodeManager dumper. This is a module-format/runtime check; Linux
// dlopen acceptance is exercised separately by the SDK-built guest target.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { GeneratedCodeArena } from '../Source/Interface/Utils/GeneratedCodeArena.mjs';

const [moduleDirectory, maximumMemoryPagesText] = process.argv.slice(2);
if (!moduleDirectory || !maximumMemoryPagesText || !/^\d+$/.test(maximumMemoryPagesText)) {
  throw new Error('usage: node harness_runtime.mjs MODULE_DIRECTORY MAX_MEMORY_PAGES');
}

const maximumMemoryPages = BigInt(maximumMemoryPagesText);
assert.ok(maximumMemoryPages > 0n, 'shared memory must have a profile-provided maximum');

const memory = new WebAssembly.Memory({
  address: 'i64',
  initial: 1n,
  maximum: maximumMemoryPages,
  shared: true,
});
const loadGeneration = generation =>
  readFileSync(join(moduleDirectory, 'generation-' + generation + '.wasm'));
const bytes0 = loadGeneration(0);
const bytes1 = loadGeneration(1);
const arena = new GeneratedCodeArena({
  memory,
  maxSlots: 2,
  maxBytes: bytes0.length + bytes1.length,
});
const generation0 = arena.publish(bytes0, 1);
const generation1 = arena.publish(bytes1, 1);
const slot0 = BigInt(generation0.firstSlot);
const slot1 = BigInt(generation1.firstSlot);
assert.equal(slot0, 1n);
assert.equal(slot1, 2n);

const state = new BigUint64Array(memory.buffer, 0, 5);
function run(remaining, start) {
  state.set([BigInt(remaining), BigInt(start.firstSlot), 0n, slot0, slot1]);
  const result = arena.invoke(start, 0, 0n);
  assert.equal(state[0], 0n, 'tail chain decremented Remaining in shared memory');
  return { result, nextSlot: state[1], value: state[2] };
}

const zero = run(0n, generation0);
assert.deepEqual(zero, { result: 0n, nextSlot: slot0, value: 0n });

const odd = run(5n, generation0);
assert.deepEqual(odd, { result: 23n, nextSlot: slot1, value: 23n });

const even = run(5n, generation1);
assert.deepEqual(even, { result: 32n, nextSlot: slot0, value: 32n });

const deep = run(5_000_000n, generation0);
assert.deepEqual(deep, { result: 27_500_000n, nextSlot: slot0, value: 27_500_000n });

console.log('runtime chain: generations 0 and 1 mutually tail-called through real table64 slots');
console.log('runtime chain: Remaining, NextSlot, and Value were read/written in shared memory64');
console.log('runtime chain: 5,000,000 transitions returned ' + deep.result + ' with a flat Wasm stack');

assert.equal(arena.release(generation1), true);
assert.throws(() => run(2n, generation0), WebAssembly.RuntimeError);
const replacement = arena.publish(bytes1, 1);
assert.equal(replacement.firstSlot, generation1.firstSlot);
assert.throws(() => run(2n, generation1), TypeError);
assert.deepEqual(run(5n, replacement), even);
arena.close();
console.log('runtime chain: released target traps, stale lease stays invalid after slot reuse, arena closes');
