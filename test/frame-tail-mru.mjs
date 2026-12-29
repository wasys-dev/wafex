// SPDX-License-Identifier: MIT
// CI: node test/frame-tail-mru.mjs path/to/reuse-compiler.wasm
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {createMemoryBlockInstantiator} from '../runtime/snapshot-block.mjs';

if (!process.argv[2]) throw Error('usage: node test/frame-tail-mru.mjs reuse-compiler.wasm');
const compiler = createSnapshotCompiler(new WebAssembly.Module(readFileSync(process.argv[2])), {
  dispatch: true, memoryProvider: 'external', externalProfile: 'general',
  collectMarkers: false, mem32Table32: true,
});
const memory = new WebAssembly.Memory({initial: 64, maximum: 64});
const dv = new DataView(memory.buffer);
const get = p => dv.getBigUint64(p, true);
const put = (p, n) => dv.setBigUint64(p, n, true);
const put32 = (p, n) => dv.setUint32(p, n, true);
const frame = 0x40000, ep = 0x8000, cache = 0x100000, other = 0x210000;
const pc = 0x400000n, a = 0x500000n, b = 0x600000n, c = 0x700000n;
const table = new WebAssembly.Table({element: 'anyfunc', initial: 8});
// A real Wasm table target makes a wrong slot observable without executing
// guest code in the target. Its result is distinct for each slot.
function target(value) {
  return new WebAssembly.Instance(new WebAssembly.Module(Uint8Array.from([
    0,97,115,109,1,0,0,0, 1,6,1,96,1,126,1,126,
    3,2,1,0, 7,7,1,3,114,117,110,0,0, 10,6,1,4,0,66,value,11,
  ]))).exports.run;
}
table.set(2, target(42));
table.set(3, target(43));
table.set(4, target(44));
let epoch = 1n, calls = 0, action = null;
function bucket(base, addr, way = 0) {
  const product = BigInt.asUintN(64, addr * 0x9e3779b97f4a7c15n);
  return base + 64 + Number(product >> 49n) * 32 + way * 16;
}
function install(base, addr, slot, e, way = 0) {
  const p = bucket(base, addr, way);
  put(p, addr);
  put32(p + 8, slot);
  put32(p + 12, Number(e & 0xffffffffn));
}
function remove(base, addr) {
  for (const way of [0, 1]) {
    const p = bucket(base, addr, way);
    put(p, 0n);
    put(p + 8, 0n);
  }
}
function setEpoch(e) {
  epoch = e;
  put(ep, e);
  put(cache, e);
}
const runtime = {
  __indirect_function_table: table,
  WafexResolveTailTarget(f) {
    assert.equal(Number(f), frame);
    const dest = get(frame + 24);
    ++calls;
    if (action) return action(dest);
    const slot = dest === a ? 2 : dest === b ? 3 : 4;
    install(cache, dest, slot, epoch, dest === b ? 1 : 0);
    return BigInt(slot);
  },
};
try {
  assert.equal(compiler.preRAColdControl(8, 1n), 1n, 'enable frame binding');
  const res = compiler.compile(pc, Buffer.from('ffe0', 'hex'), 1, 64, {
    tailChaining: true, mem32Table32: true,
  });
  assert(res.block instanceof Uint8Array);
  const bytes = Buffer.from(res.block), trailer = bytes.length - 19;
  assert(trailer >= 8);
  assert.deepEqual([...bytes.subarray(trailer, trailer + 11)], [0,17,8,...Buffer.from('wafex.fp')]);
  assert.equal(bytes.readBigUInt64LE(trailer + 11), pc);
  const run = createMemoryBlockInstantiator(memory, runtime, {
    general: true, tailChaining: true, mem32Table32: true,
  })(new WebAssembly.Module(bytes)).exports.run;

  function invoke(dest) {
    new Uint8Array(memory.buffer, frame, 4200).fill(0);
    put(frame + 24, pc);
    put(frame + 32, dest);
    put(frame + 1920, BigInt(ep));
    put(frame + 3344, BigInt(cache));
    put32(frame + 4112, 64);
    const result = run(BigInt(frame));
    assert.equal(get(frame + 24), dest, 'tail publishes the live RIP');
    assert.equal(dv.getUint32(frame + 4112, true), 63, 'source instruction charged');
    return result;
  }
  setEpoch(1n);
  assert.equal(invoke(a), 42n);
  assert.equal(calls, 1);
  assert.equal(get(cache + 16), a, 'verified L2 entry promoted');
  remove(cache, a); // Simulate a set conflict after the promotion.
  assert.equal(invoke(a), 42n);
  assert.equal(calls, 1, 'MRU hit skips the helper and resolver');

  assert.equal(invoke(b), 43n); // Resolver installs in way 1.
  assert.equal(calls, 2);
  assert.equal(get(cache + 16), b);
  assert.equal(get(cache + 32), a, 'previous entry retained');
  remove(cache, b);
  assert.equal(invoke(a), 42n);
  assert.equal(invoke(b), 43n);
  assert.equal(calls, 2, 'both recent entries hit without L2');

  // A changed full epoch must not use a previous slot, even if the PC matches.
  setEpoch(2n);
  action = dest => { install(cache, dest, 4, epoch); return 4n; };
  assert.equal(invoke(a), 44n);
  assert.equal(calls, 3);
  remove(cache, a);
  assert.equal(invoke(a), 44n);
  assert.equal(calls, 3);

  // An unconfirmed resolver result cannot be published into the MRU.
  const before0 = get(cache + 16), before1 = get(cache + 32);
  action = dest => { install(cache, dest, 2, epoch); return 3n; };
  assert.equal(invoke(c), 43n);
  assert.equal(get(cache + 16), before0);
  assert.equal(get(cache + 32), before1);
  remove(cache, c);

  // A changed epoch or binding while the helper is out must forbid refill.
  action = dest => {
    install(cache, dest, 2, epoch);
    setEpoch(3n);
    return 2n;
  };
  assert.equal(invoke(c), 42n);
  assert.equal(get(cache + 16), before0);
  remove(cache, c);
  put(other, epoch);
  action = dest => {
    install(cache, dest, 2, epoch);
    put(frame + 3344, BigInt(other));
    return 2n;
  };
  assert.equal(invoke(c), 42n);
  assert.equal(get(cache + 16), before0);
  assert.equal(get(other + 16), 0n);

  // A matching key with an empty slot must never call table index zero.
  remove(cache, c);
  put(cache + 16, c);
  put32(cache + 24, 0);
  put32(cache + 28, Number(epoch));
  action = dest => { install(cache, dest, 2, epoch); return 2n; };
  const priorCalls = calls;
  assert.equal(invoke(c), 42n);
  assert.equal(calls, priorCalls + 1);
  console.log('frame-tail-mru: hits, collisions, epochs and refill guards passed');
} finally {
  compiler.close();
}
