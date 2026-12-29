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

test('sample collisions use a full key while retaining exact bytes and LRU', () => {
  const cache = createBoundedModuleReuse({maxEntries:32, maxBytes:32768, maxSingleBytes:1024});
  // Word 1 is between sampled words for a 1024-byte input.
  const bytes = id => {
    const block = new Uint8Array(1024);
    new Uint32Array(block.buffer)[1] = id;
    return block;
  };
  const keys = new Set();
  for (let id = 1; id <= 32; ++id) {
    const ticket = cache.lookup(bytes(id));
    assert.equal(ticket.module, undefined);
    keys.add(ticket.hash);
    assert.equal(cache.publish(ticket, {id}), true);
  }
  assert.equal(keys.size, 1, 'the fixture exercises a sampled-key collision');
  const before = cache.snapshot();
  for (let id = 1; id <= 32; ++id)
    assert.equal(cache.lookup(bytes(id)).module.id, id);
  assert.equal(cache.snapshot().fullComparisons - before.fullComparisons, 32,
    'the promoted group compares only the matching full key');
  const ticket = cache.lookup(bytes(33));
  assert.equal(cache.publish(ticket, {id:33}), true);
  assert.equal(cache.lookup(bytes(1)).module, undefined);
  assert.equal(cache.lookup(bytes(33)).module.id, 33);
  assert.equal(cache.snapshot().evictions, 1);
  cache.clear();
  assert.equal(cache.lookup(bytes(33)).module, undefined);
});

test('unaligned and shared inputs retain private miss snapshots', () => {
  const cache = createBoundedModuleReuse({maxSingleBytes:1027});
  for (const buffer of [new ArrayBuffer(1030), new SharedArrayBuffer(1030)]) {
    const input = new Uint8Array(buffer, 1, 1027);
    input.fill(42);
    const ticket = cache.lookup(input);
    input[1026] = 9;
    const changed = cache.lookup(input);
    assert.equal(ticket.bytes[1026], 42);
    assert.equal(changed.bytes[1026], 9);
    assert.equal(cache.publish(ticket, {value:42}), true);
    assert.equal(cache.publish(changed, {value:9}), true);
    assert.equal(cache.lookup(input).module.value, 9);
    input[1026] = 42;
    assert.equal(cache.lookup(input).module.value, 42);
    cache.clear();
  }
});
