// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import test from 'node:test';
import {createBoundedInstanceReuse} from '../runtime/instance-reuse.mjs';
import {createBlockReuse} from '../runtime/block-reuse.mjs';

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

function fixture(maxEntries = 2, reuseBurstInstances = false) {
  const pool = createBoundedInstanceReuse({maxEntries, resetMIC:true, reuseBurstInstances});
  const env = {memory:new WebAssembly.Memory({initial:1})};
  const instantiate = module => new WebAssembly.Instance(module, {env});
  const module = new WebAssembly.Module(bytes);
  const owners = new WeakMap();
  const releaseWithOwner = pool.release;
  if (reuseBurstInstances)
    pool.release = (m, instance) => releaseWithOwner(m, instance, owners.get(instance));
  const acquire = (m = module, bind = instantiate) => {
    const owner = {};
    const instance = pool.acquire(m, bytes, false, bind, true, owner);
    if (reuseBurstInstances) owners.set(instance, owner);
    return instance;
  };
  function warm(m = module) {
    for (let i = 0; i < 3; ++i) {
      const instance = acquire(m);
      assert.equal(pool.release(m, instance), false);
    }
  }
  return {pool, module, acquire, warm, releaseWithOwner, ownerOf:instance => owners.get(instance)};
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

test('burst reuse retains concurrent instances and resets each extra hit', () => {
  const {pool, module, acquire, warm} = fixture(3, true);
  warm();
  const first = acquire(), second = acquire(), third = acquire();
  for (const instance of [first, second, third]) {
    assert.equal(instance.exports.run(), 0n);
    assert.equal(pool.release(module, instance), true);
  }
  assert.equal(pool.release(module, first), false);
  assert.equal(pool.snapshot().entries, 3);
  assert.equal(pool.snapshot().burstAdmissions, 2);
  const a = acquire(), b = acquire(), c = acquire();
  assert.equal(a, first);
  assert.notEqual(b, c);
  assert.ok([second, third].includes(b) && [second, third].includes(c));
  for (const instance of [a, b, c]) assert.equal(instance.exports.run(), 0n);
  assert.equal(pool.snapshot().micResetHits, 3);
  assert.equal(pool.snapshot().burstHits, 2);
  assert.equal(pool.snapshot().entries, 0);
  pool.clear();
});

test('burst entries share the global cap and cannot cross bindings or clear', () => {
  const {pool, module, acquire, warm} = fixture(2, true);
  const other = new WebAssembly.Module(bytes);
  warm();
  warm(other);
  const first = acquire(), second = acquire(), third = acquire(other);
  second.exports.run();
  for (const [m, instance] of [[module, first], [module, second], [other, third]])
    assert.equal(pool.release(m, instance), true);
  assert.equal(pool.snapshot().entries, 2);
  assert.equal(pool.snapshot().evictions, 1);
  assert.equal(pool.release(module, first), false);
  assert.equal(acquire(), second);
  assert.equal(second.exports.run(), 0n);
  assert.equal(pool.snapshot().burstHits, 1);
  assert.equal(pool.release(other, second), false);
  assert.equal(pool.release(module, second), true);
  assert.equal(pool.release(module, second), false);
  pool.clear();
  warm();
  assert.equal(pool.release(module, second), false);
  assert.equal(pool.release(other, third), false);
  pool.clear();
});

test('a failed burst reset is removed without returning the instance to the pool', () => {
  const {pool, module, acquire, warm} = fixture(2, true);
  warm();
  const good = acquire();
  const broken = acquire(module, () => ({exports:{r() { throw Error('reset failed'); }}}));
  assert.equal(pool.release(module, good), true);
  assert.equal(pool.release(module, broken), true);
  assert.equal(acquire(), good);
  assert.throws(() => acquire(), /reset failed/);
  assert.equal(pool.release(module, broken), false);
  assert.equal(pool.snapshot().entries, 0);
  assert.equal(pool.snapshot().burstHits, 0);
  assert.equal(pool.release(module, good), true);
  pool.clear();
});

test('a duplicate instantiator result cannot create an overlapping burst lease', () => {
  const {pool, module, acquire, warm} = fixture(2, true);
  warm();
  const active = acquire();
  assert.throws(() => acquire(module, () => active), /owned instance/);
  assert.equal(pool.release(module, active), false);
  assert.notEqual(acquire(), active);
  pool.clear();
});

test('clear during a burst reset leaves new leases isolated', () => {
  const {pool, module, acquire, warm} = fixture(2, true);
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

test('a late release cannot return an instance owned by a newer checkout', () => {
  const {pool, module, acquire, warm, releaseWithOwner, ownerOf} = fixture(2, true);
  warm();
  const first = acquire();
  const oldOwner = ownerOf(first);
  assert.equal(pool.release(module, first), true);
  const current = acquire();
  assert.equal(current, first);
  assert.equal(releaseWithOwner(module, current, oldOwner), false);
  assert.equal(pool.release(module, current), true);
  pool.clear();
});

test('block leases protect burst instances from stale block releases', () => {
  const memory = new WebAssembly.Memory({initial:1});
  const cache = createBlockReuse({
    memory, general:true, boundInstantiator:true, allowInstanceReuse:true,
    resetMIC:true, reuseBurstInstances:true, maxIdleInstances:2,
    instantiate:module => new WebAssembly.Instance(module, {env:{memory}}),
    validate() {},
  });
  function prepare() {
    const block = cache.prepare(bytes);
    cache.publish(block);
    return block;
  }
  for (let i = 0; i < 3; ++i) cache.release(prepare());
  const first = prepare(), second = prepare();
  cache.release(first);
  cache.release(second);
  const a = prepare(), b = prepare();
  assert.equal(a.instance, first.instance);
  assert.equal(b.instance, second.instance);
  cache.release(first);
  assert.equal(cache.stats().instanceReuse.entries, 0);
  assert.equal(cache.stats().instanceReuse.burstHits, 1);
  cache.release(a);
  cache.release(b);
  cache.clear();
});
