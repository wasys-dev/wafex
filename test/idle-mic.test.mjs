// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import test from 'node:test';
import {createBoundedInstanceReuse} from '../runtime/instance-reuse.mjs';

const section = (id, body) => [id, body.length, ...body];
const init = [0x42, 0x80, 0x80, 0x80, 0x80, 0x10];
const body = [0, 0x23, 0, ...init, 0x85, 0x42, 1, 0x24, 0, 0x0b];

// The exported function reports the old cell's difference from the sentinel
// and dirties it. All section lengths in this small fixture fit in one byte.
const bytes = Uint8Array.from([
  0, 97, 115, 109, 1, 0, 0, 0,
  ...section(1, [1, 0x60, 0, 1, 0x7e]),
  ...section(2, [1, 3, 101, 110, 118, 6, 109, 101, 109, 111, 114, 121, 2, 0, 1]),
  ...section(3, [1, 0]),
  ...section(6, [1, 0x7e, 1, ...init, 0x0b]),
  ...section(7, [1, 3, 114, 117, 110, 0, 0]),
  ...section(10, [1, body.length, ...body]),
]);

function fixture(maxEntries = 2) {
  const pool = createBoundedInstanceReuse({maxEntries, resetMIC:true});
  const env = {memory:new WebAssembly.Memory({initial:1})};
  const instantiate = module => new WebAssembly.Instance(module, {env});
  const module = new WebAssembly.Module(bytes);
  const acquire = (m = module, bind = instantiate) => pool.acquire(m, bytes, false, bind, true);
  function warm(m = module) {
    for (let i = 0; i < 3; ++i) {
      const instance = acquire(m);
      assert.equal(pool.release(m, instance), false);
    }
  }
  return {pool, module, acquire, warm};
}

test('concurrent checkouts retain the reset belonging to each idle instance', () => {
  const {pool, module, acquire, warm} = fixture();
  warm();
  const first = acquire(), second = acquire();
  assert.notEqual(first, second);
  assert.equal(first.exports.run(), 0n);
  assert.equal(second.exports.run(), 0n);
  assert.equal(pool.release(module, first), true);
  assert.equal(pool.release(module, second), false);
  const a = acquire();
  assert.equal(a, first);
  assert.equal(a.exports.run(), 0n);
  assert.equal(pool.release(module, second), true);
  assert.equal(pool.release(module, a), false);
  const b = acquire();
  assert.equal(b, second);
  assert.equal(b.exports.run(), 0n);
  assert.equal(pool.snapshot().micResetHits, 2);
  pool.clear();
  assert.equal(pool.release(module, b), false);
});

test('eviction drops the idle reset along with its instance', () => {
  const {pool, module, acquire, warm} = fixture(1);
  const other = new WebAssembly.Module(bytes);
  warm();
  warm(other);
  const first = acquire(), second = acquire(other);
  first.exports.run();
  second.exports.run();
  assert.equal(pool.release(module, first), true);
  assert.equal(pool.release(other, second), true);
  assert.equal(pool.snapshot().evictions, 1);
  const replacement = acquire();
  assert.notEqual(replacement, first);
  assert.equal(replacement.exports.run(), 0n);
  assert.equal(pool.snapshot().micResetHits, 0);
  const reused = acquire(other);
  assert.equal(reused, second);
  assert.equal(reused.exports.run(), 0n);
  pool.clear();
});

test('a failing reset removes the idle entry before propagating the error', () => {
  const {pool, module, acquire, warm} = fixture();
  warm();
  const broken = acquire(module, () => ({exports:{r() { throw Error('reset failed'); }}}));
  assert.equal(pool.release(module, broken), true);
  assert.throws(() => acquire(), /reset failed/);
  assert.equal(pool.snapshot().entries, 0);
  assert.equal(pool.snapshot().micResetHits, 0);
  assert.equal(pool.release(module, broken), false);
  assert.equal(acquire().exports.run(), 0n);
  pool.clear();
});

test('safe and MIC instances keep separate idle state', () => {
  const {pool, module, acquire, warm} = fixture();
  const safeBytes = Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0);
  const safeModule = new WebAssembly.Module(safeBytes);
  const acquireSafe = () => pool.acquire(safeModule, safeBytes, false,
    m => new WebAssembly.Instance(m));
  const safe = acquireSafe();
  assert.equal(pool.release(safeModule, safe), true);
  assert.equal(acquireSafe(), safe);
  assert.equal(pool.snapshot().micResetHits, 0);
  warm();
  const mic = acquire();
  assert.equal(mic.exports.run(), 0n);
  assert.equal(pool.release(module, mic), true);
  assert.equal(pool.release(safeModule, safe), true);
  assert.equal(acquireSafe(), safe);
  assert.equal(pool.snapshot().micResetHits, 0);
  assert.equal(acquire(), mic);
  assert.equal(mic.exports.run(), 0n);
  assert.equal(pool.snapshot().micResetHits, 1);
  pool.clear();
});

test('the hot node and older nodes preserve eviction order', () => {
  const {pool, module, acquire, warm} = fixture(3);
  const modules = [module, ...Array.from({length:3}, () => new WebAssembly.Module(bytes))];
  modules.forEach(m => warm(m));
  const held = modules.map(m => acquire(m));
  held.forEach(instance => assert.equal(instance.exports.run(), 0n));
  for (let i = 0; i < 3; ++i) assert.equal(pool.release(modules[i], held[i]), true);
  assert.equal(acquire(modules[1]), held[1]);
  assert.equal(held[1].exports.run(), 0n);
  assert.equal(pool.release(modules[3], held[3]), true);
  assert.equal(pool.release(modules[1], held[1]), true);
  assert.equal(pool.snapshot().evictions, 1);
  assert.equal(pool.release(modules[0], held[0]), false);
  assert.equal(acquire(modules[1]), held[1]);
  assert.equal(held[1].exports.run(), 0n);
  assert.equal(acquire(modules[2]), held[2]);
  assert.equal(held[2].exports.run(), 0n);
  pool.clear();
});

test('clear invalidates both idle and in-flight instances after re-audit', () => {
  const {pool, module, acquire, warm} = fixture();
  warm();
  const idle = acquire(), inFlight = acquire();
  assert.equal(pool.release(module, idle), true);
  pool.clear();
  warm();
  const fresh = acquire();
  assert.equal(pool.release(module, idle), false);
  assert.equal(pool.release(module, inFlight), false);
  assert.equal(pool.release(module, fresh), true);
  assert.equal(acquire(), fresh);
  assert.equal(fresh.exports.run(), 0n);
  pool.clear();
});

test('a checkout cannot be returned under a different module', () => {
  const {pool, module, acquire, warm} = fixture();
  const other = new WebAssembly.Module(bytes);
  warm();
  warm(other);
  const instance = acquire();
  assert.equal(pool.release(other, instance), false);
  assert.equal(pool.release(module, instance), true);
  assert.equal(acquire(), instance);
  assert.equal(instance.exports.run(), 0n);
  pool.clear();
});

test('reentrant clear during reset leaves the new generation intact', () => {
  const {pool, module, acquire, warm} = fixture();
  warm();
  let inner;
  const outer = acquire(module, () => ({exports:{r() {
    pool.clear();
    warm();
    inner = acquire();
  }}}));
  assert.equal(pool.release(module, outer), true);
  assert.equal(acquire(), outer);
  assert.equal(pool.release(module, outer), false);
  assert.equal(pool.release(module, inner), true);
  assert.equal(acquire(), inner);
  assert.equal(inner.exports.run(), 0n);
  pool.clear();
});
