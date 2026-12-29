// SPDX-License-Identifier: MIT
// Unit-level cache contract. Real compiler proof generation is covered by
// snapshot-linked-pc.mjs; these fixtures exercise ownership and lifecycle only.
import assert from 'node:assert/strict';
import {createLinkedBlockReuse} from '../runtime/linked-block-reuse.mjs';

const options = () => ({
  memoryPages: 1, mem32Table32: false, tailChaining: false, multiblock: false,
  hoistFastMem: false, elideStraightlineBudgetCheck: false, inlineTlb: false,
  branchPage: false, compat32: false, coldTrial: false, coldProbe: false,
  coldReadOnly: false, relocatablePC: true, observeLinkedPC: false, stagedP2: false,
});
const a = 0x400100n, b = 0x500100n;
const source = () => Buffer.from([0x48, 0x89, 0xd8]);
const wasm = () => Buffer.from([0, 97, 115, 109, 1, 0, 0, 0]);
const result = (pc, opts = options()) => ({
  block: wasm(), decodedBytes: 3, telemetry: {decoded: 1, blocks: 1, postRA: true,
    request: 777, compilerLinearBytes: 12345},
  relocatablePC: {
    entryPC: pc, exitOffset: 3n, memoryPages: opts.memoryPages, mem32Table32: opts.mem32Table32,
    options: {
      tailChaining: opts.tailChaining, multiblock: opts.multiblock, hoistFastMem: opts.hoistFastMem,
      elideStraightlineBudgetCheck: opts.elideStraightlineBudgetCheck,
      inlineTlb: opts.inlineTlb, branchPage: opts.branchPage,
    },
  },
});

{
  // Same key prefix, same page offset, different byte beyond the prefix.
  const cache = createLinkedBlockReuse();
  const original = Buffer.concat([source(), Buffer.alloc(64)]);
  assert(cache.remember(a, original, 1, options(), result(a)));
  const changed = Buffer.from(original);
  changed[48] = 1;
  assert.equal(cache.lookup(b, changed, 1, options()), null);
  assert.equal(cache.stats.collisions, 1);
  assert(cache.lookup(b, original, 1, options()));
}

{
  const cache = createLinkedBlockReuse({maxBytes: 22, maxEntries: 2});
  const input = source(), compiled = result(a), opts = options();
  assert.equal(cache.remember(a, input, 1, opts, compiled), true);
  assert.equal(cache.stats.entries, 1);
  assert.equal(cache.stats.bytes, 11);

  // Neither a Buffer's backing storage nor proof/options objects are retained.
  input.fill(0);
  compiled.block.fill(0);
  compiled.telemetry.decoded = 99;
  compiled.relocatablePC.exitOffset = 99n;
  compiled.relocatablePC.options.tailChaining = true;
  opts.memoryPages = 2;
  const hit = cache.lookup(b, source(), 1, options());
  assert(hit);
  assert.deepEqual([...hit.block], [...wasm()]);
  assert.equal(hit.decodedBytes, 3);
  assert.equal(hit.relocatablePC.entryPC, b);
  assert.equal(hit.relocatablePC.exitOffset, 3n);
  assert.deepEqual(hit.telemetry, {decoded: 1, blocks: 1, postRA: true});
  assert.equal(Object.hasOwn(hit.telemetry, 'request'), false);
  assert.equal(Object.hasOwn(hit.telemetry, 'compilerLinearBytes'), false);

  // A caller may modify the returned bytes without poisoning later hits.
  hit.block.fill(0);
  hit.telemetry.decoded = 99;
  const again = cache.lookup(a, source(), 1, options());
  assert(again);
  assert.deepEqual([...again.block], [...wasm()]);
  assert.equal(again.telemetry.decoded, 1);

  const changed = source();
  changed[2] ^= 1;
  assert.equal(cache.lookup(b, changed, 1, options()), null);
  assert.equal(cache.lookup(b + 1n, source(), 1, options()), null);
  assert.equal(cache.lookup(b, source(), 2, options()), null);
  assert.equal(cache.lookup(b, source(), 1, {...options(), memoryPages: 2}), null);
  assert.equal(cache.lookup(b, source(), 1, {...options(), tailChaining: true}), null);
  assert.equal(cache.lookup(b, source(), 1, {...options(), stagedP2: true}), null);
  assert.equal(cache.lookup(b, source(), 1, {...options(), unknownFlag: false}), null);
  const shared = new Uint8Array(new SharedArrayBuffer(3));
  shared.set(source());
  assert.equal(cache.lookup(b, shared, 1, options()), null);

  // Invalid requests and unproven results cannot displace a valid entry.
  assert.equal(cache.remember(b, source(), 1, options(), {...result(b), relocatablePC: null}), false);
  assert.equal(cache.remember(b, source(), 1, options(), {...result(b), decodedBytes: 0}), false);
  assert.equal(cache.remember(b, source(), 1, options(), result(a)), false);
  assert.equal(cache.remember(b, source(), 1, {...options(), tailChaining: true}, result(b)), false);
  const crossing = 0x700ffen;
  assert.equal(cache.remember(crossing, source(), 1, options(), result(crossing)), false);
  assert.equal(cache.lookup(crossing, source(), 1, options()), null);
  // The snapshot fits, but the proven exit crosses the page.
  const exitCrossing = 0x700ffdn;
  assert.equal(cache.remember(exitCrossing, source(), 1, options(), result(exitCrossing)), false);
  assert.equal(cache.stats.entries, 1);
  assert.equal(cache.stats.evictions, 0);
  assert(cache.lookup(b, source(), 1, options()));

  const c = 0x400200n, d = 0x400300n;
  assert.equal(cache.remember(c, source(), 1, options(), result(c)), true);
  assert(cache.lookup(b, source(), 1, options())); // A becomes most recent
  assert.equal(cache.remember(d, source(), 1, options(), result(d)), true);
  assert.equal(cache.stats.entries, 2);
  assert.equal(cache.stats.bytes, 22);
  assert.equal(cache.stats.evictions, 1);
  assert.equal(cache.lookup(c, source(), 1, options()), null);
  assert(cache.lookup(a, source(), 1, options()));
  assert(cache.lookup(d, source(), 1, options()));

  const hits = cache.stats.hits, misses = cache.stats.misses;
  cache.clear();
  assert.equal(cache.stats.entries, 0);
  assert.equal(cache.stats.bytes, 0);
  assert.equal(cache.stats.hits, hits);
  assert.equal(cache.stats.misses, misses);
  assert.equal(cache.lookup(a, source(), 1, options()), null);
  cache.clear(); // closing twice is harmless
  assert.equal(cache.stats.entries, 0);
  assert.equal(cache.stats.bytes, 0);
}

{
  // Byte pressure independent of the entry limit.
  const cache = createLinkedBlockReuse({maxBytes: 21, maxEntries: 8});
  const c = 0x400200n;
  assert.equal(cache.remember(a, source(), 1, options(), result(a)), true);
  assert.equal(cache.remember(c, source(), 1, options(), result(c)), true);
  assert.equal(cache.stats.entries, 1);
  assert.equal(cache.stats.bytes, 11);
  assert.equal(cache.stats.evictions, 1);
  assert.equal(cache.lookup(a, source(), 1, options()), null);
  assert(cache.lookup(c, source(), 1, options()));
  cache.clear();
}
{
  // Entry pressure independent of the byte limit.
  const cache = createLinkedBlockReuse({maxBytes: 100, maxEntries: 1});
  const c = 0x400200n;
  assert.equal(cache.remember(a, source(), 1, options(), result(a)), true);
  assert.equal(cache.remember(c, source(), 1, options(), result(c)), true);
  assert.equal(cache.stats.entries, 1);
  assert.equal(cache.stats.evictions, 1);
  assert.equal(cache.lookup(a, source(), 1, options()), null);
  assert(cache.lookup(c, source(), 1, options()));
  cache.clear();
}
{
  const cache = createLinkedBlockReuse({maxBytes: 10, maxEntries: 1});
  assert.equal(cache.remember(a, source(), 1, options(), result(a)), false);
  assert.equal(cache.stats.entries, 0);
  assert.equal(cache.stats.bytes, 0);
  const disabled = createLinkedBlockReuse({maxBytes: 100, maxEntries: 0});
  assert.equal(disabled.remember(a, source(), 1, options(), result(a)), false);
  assert.equal(disabled.lookup(a, source(), 1, options()), null);
  assert.throws(() => createLinkedBlockReuse({maxBytes: -1}), RangeError);
  assert.throws(() => createLinkedBlockReuse({maxEntries: 1.5}), RangeError);
}
console.log('LINKED_BLOCK_CAPACITY_OK');
