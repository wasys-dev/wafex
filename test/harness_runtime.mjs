// SPDX-License-Identifier: MIT
// Raw Node acceptance for the table64/shared-memory64 modules emitted by the
// native CodeManager dumper. This is a module-format/runtime check; Linux
// dlopen acceptance is exercised separately by the SDK-built guest target.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { join } from 'node:path';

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
const table = new WebAssembly.Table({
  address: 'i64',
  element: 'anyfunc',
  initial: 0n,
});
const imports = { env: { memory, __indirect_function_table: table } };

async function instantiateGeneration(generation) {
  const bytes = readFileSync(join(moduleDirectory, 'generation-' + generation + '.wasm'));
  // For a byte source, instantiate returns { module, instance }; keeping both
  // values explicit avoids treating the result object as an Instance.
  const { module, instance } = await WebAssembly.instantiate(bytes, imports);
  assert.ok(module instanceof WebAssembly.Module, 'generation ' + generation + ' compiled');
  assert.equal(typeof instance.exports.b0, 'function', 'generation ' + generation + ' exports b0');

  const moduleImports = WebAssembly.Module.imports(module);
  assert.deepEqual(
    moduleImports.map(({ module: name, name: field, kind }) => [name, field, kind]).sort(),
    [
      ['env', '__indirect_function_table', 'table'],
      ['env', 'memory', 'memory'],
    ],
    'generation ' + generation + ' imports only the shared memory and dispatch table',
  );
  return instance;
}

const generation0 = await instantiateGeneration(0);
const generation1 = await instantiateGeneration(1);

const slot0 = table.grow(1n);
const slot1 = table.grow(1n);
assert.equal(slot0, 0n);
assert.equal(slot1, 1n);
table.set(slot0, generation0.exports.b0);
table.set(slot1, generation1.exports.b0);

const state = new BigUint64Array(memory.buffer, 0, 5);
function run(remaining, startSlot) {
  state.set([BigInt(remaining), startSlot, 0n, slot0, slot1]);
  const result = table.get(startSlot)(0n);
  assert.equal(state[0], 0n, 'tail chain decremented Remaining in shared memory');
  return { result, nextSlot: state[1], value: state[2] };
}

const zero = run(0n, slot0);
assert.deepEqual(zero, { result: 0n, nextSlot: slot0, value: 0n });

const odd = run(5n, slot0);
assert.deepEqual(odd, { result: 23n, nextSlot: slot1, value: 23n });

const even = run(5n, slot1);
assert.deepEqual(even, { result: 32n, nextSlot: slot0, value: 32n });

const deep = run(5_000_000n, slot0);
assert.deepEqual(deep, { result: 27_500_000n, nextSlot: slot0, value: 27_500_000n });

console.log('runtime chain: generations 0 and 1 mutually tail-called through real table64 slots');
console.log('runtime chain: Remaining, NextSlot, and Value were read/written in shared memory64');
console.log('runtime chain: 5,000,000 transitions returned ' + deep.result + ' with a flat Wasm stack');
