// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {createCirMemo} from '../runtime/cir-memo.mjs';

const base = 0x500000n;
const limit = 8;
const pages = 16;
const pcAt = i => base + BigInt(i * 16);
const inputAt = i => Uint8Array.of(i & 255);

function cirAt(pc) {
  const cir = new Uint8Array(40);
  cir.set([0x43, 0x49, 0x52, 0x33]);
  const header = new DataView(cir.buffer);
  header.setUint32(4, cir.byteLength, true);
  header.setBigUint64(8, pc, true);
  return cir;
}

function insert(memo, i) {
  const pc = pcAt(i);
  const input = inputAt(i);
  assert.equal(memo.lookup(pc, input, limit, pages), null);
  assert(memo.remember(pc, input, limit, pages,
    {cir:cirAt(pc), consumedBytes:1, decoded:1}));
}

assert.equal(createCirMemo().snapshot().segmented, false);
assert.equal(createCirMemo().snapshot().slotCount, 4096);
assert.equal(createCirMemo({expanded:true}).snapshot().segmented, false);

// Fill the actual slot bound with tiny synthetic records. No compiler or VM is used.
const memo = createCirMemo({segmented:true});
assert.equal(memo.snapshot().slotCount, 16384);
assert.equal(memo.snapshot().storageLimitBytes, 16 * 1024 * 1024);
for (let i = 0; i < 16384; i++) insert(memo, i);

// A second access promotes each record. Touch the protected records again so
// crossing the quota exercises CLOCK's second chance and demotion.
for (let i = 0; i < 12288; i++)
  assert(memo.lookup(pcAt(i), inputAt(i), limit, pages));
for (let i = 0; i < 12288; i++)
  assert(memo.lookup(pcAt(i), inputAt(i), limit, pages));
assert(memo.lookup(pcAt(12288), inputAt(12288), limit, pages));
let state = memo.snapshot();
assert.equal(state.promotions, 12289);
assert.equal(state.protectedEntries, 12288);
assert.equal(state.demotions, 1);
assert(state.secondChances > 0);
assert.equal(state.probationEntries + state.protectedEntries, state.entries);

for (let i = 16384; i < 16512; i++) insert(memo, i);
state = memo.snapshot();
assert.equal(state.entries, 16384);
assert.equal(state.evictions, 128);
assert.equal(state.capacityEvictions, 128);
assert(state.storageBytes <= state.storageLimitBytes);
assert(memo.lookup(pcAt(100), inputAt(100), limit, pages), 'reused block survives one-off churn');
assert.equal(memo.lookup(pcAt(12289), inputAt(12289), limit, pages), null,
  'a one-use probation block is evicted first');

// The direct-copy path still checks the full key and never exposes cached bytes.
const out = new Uint8Array(40);
const copied = memo.lookupCopyInto(pcAt(100), inputAt(100), limit, pages, () => out);
assert(copied?.directCopied && copied.valid);
assert.deepEqual(out, cirAt(pcAt(100)));
assert.equal(memo.lookup(pcAt(100), Uint8Array.of(0xff), limit, pages), null);
assert.equal(memo.lookup(pcAt(100), inputAt(100), limit + 1, pages), null);
assert.equal(memo.lookup(pcAt(100), inputAt(100), limit, pages + 1), null);
assert(memo.lookup(pcAt(100), inputAt(100), limit, pages));

// Replacement and clear must unlink the correct segment and reset gauges.
const changed = Uint8Array.of(0xff);
assert.equal(memo.lookup(pcAt(100), changed, limit, pages), null);
assert(memo.remember(pcAt(100), changed, limit, pages,
  {cir:cirAt(pcAt(100)), consumedBytes:1, decoded:1}));
assert.equal(memo.lookup(pcAt(100), inputAt(100), limit, pages), null);
assert(memo.lookup(pcAt(100), changed, limit, pages));
memo.clear();
state = memo.snapshot();
assert.equal(state.entries, 0);
assert.equal(state.storageBytes, 0);
assert.equal(state.probationEntries, 0);
assert.equal(state.protectedEntries, 0);
insert(memo, 0);
assert(memo.lookup(pcAt(0), inputAt(0), limit, pages));

console.log('segmented CIR memo: PASS');
