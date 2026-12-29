// SPDX-License-Identifier: MIT
import test from 'node:test';
import assert from 'node:assert/strict';
import {createBoundedModuleReuse} from '../runtime/bounded-module-reuse.mjs';

// Distinct two-word fixtures with identical bucket keys. Always compare the
// full snapshot, including when a duplicate is published after another miss.
function fixture(id) {
  const first = Math.imul((0x811c9dc5 ^ 8) ^ id, 0x01000193);
  return new Uint8Array(Uint32Array.of(id, first).buffer);
}

test('collision chain survives independent recency changes and eviction', () => {
  const cache = createBoundedModuleReuse({maxEntries:3, maxBytes:24, maxSingleBytes:8});
  const add = id => {
    const ticket = cache.lookup(fixture(id));
    assert.equal(ticket.module, undefined);
    assert.equal(cache.publish(ticket, {id}), true);
    return ticket.hash;
  };
  const late = cache.lookup(fixture(1));
  for (const id of [1, 2, 3]) assert.equal(add(id), late.hash);
  assert.equal(cache.publish(late, {id:99}), false);
  assert.equal(cache.lookup(fixture(1)).module.id, 1);
  add(4); // Evict the middle entry in the collision chain.
  assert.equal(cache.lookup(fixture(2)).module, undefined);
  for (const id of [1, 3, 4]) assert.equal(cache.lookup(fixture(id)).module.id, id);
  for (const id of [5, 6, 7]) add(id);
  assert.equal(cache.snapshot().evictions, 4);
  cache.clear();
  assert.equal(cache.lookup(fixture(7)).module, undefined);
  add(7);
  assert.equal(cache.snapshot().bytes, 8);
});

test('byte pressure, duplicate lookups and clear match an exact LRU', () => {
  for (const maxEntries of [1, 3, 16]) {
    const cache = createBoundedModuleReuse({maxEntries, maxBytes:133, maxSingleBytes:100});
    const ref = new Map();
    let bytes = 0;
    let seed = 17;
    for (let i = 0; i < 3000; i++) {
      if (i % 761 === 0) { cache.clear(); ref.clear(); bytes = 0; }
      seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
      const key = seed % 25;
      const block = new Uint8Array(1 + (key * 11) % 97).fill(key);
      const ticket = cache.lookup(block);
      const current = ref.get(key);
      assert.equal(ticket.module, current);
      if (current) {
        ref.delete(key);
        ref.set(key, current);
      } else {
        while (ref.size >= maxEntries || bytes + block.length > 133) {
          const victim = ref.keys().next().value;
          bytes -= ref.get(victim).length;
          ref.delete(victim);
        }
        ref.set(key, block);
        bytes += block.length;
        assert.ok(cache.publish(ticket, block));
      }
      assert.equal(cache.snapshot().bytes, bytes);
      assert.equal(cache.snapshot().entries, ref.size);
    }
  }
});
