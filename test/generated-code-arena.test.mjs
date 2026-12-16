// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import test from 'node:test';

import { GeneratedCodeArena } from '../Source/Interface/Utils/GeneratedCodeArena.mjs';
import { createGeneratedCodeImports } from '../Source/Interface/Utils/GeneratedCodeImports.mjs';

const memoryMaximum = 2;
const i32 = 0x7f;
const i64 = 0x7e;

function uleb(value) {
  const bytes = [];
  do {
    const next = value % 128;
    value = Math.floor(value / 128);
    bytes.push(next | (value ? 0x80 : 0));
  } while (value);
  return bytes;
}

const vector = entries => [...uleb(entries.length), ...entries.flat()];
const name = text => vector(Array.from(new TextEncoder().encode(text)));
const section = (id, payload) => [id, ...vector(payload)];
const local0 = [0x20, 0];

function generatedModule(bodies, { valueType = i64, maximum = memoryMaximum, helpers = [] } = {}) {
  const envImport = (field, kind, type) => [...name('env'), ...name(field), kind, ...type];
  const body = instructions => vector([0, ...instructions, 0x0b]); // No locals and a final end.
  return Uint8Array.from([
    0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...section(1, vector([[0x60, 1, valueType, 1, valueType]])),
    ...section(2, vector([
      envImport('memory', 2, [7, 0, ...uleb(maximum)]), // Shared memory64, min 0, declared max.
      envImport('__indirect_function_table', 1, [0x70, 4, 0]), // funcref table64, min 0.
      ...helpers.map(helper => envImport(helper, 0, [0])),
    ])),
    ...section(3, vector(bodies.map(() => 0))),
    ...section(7, vector(bodies.map((_, i) => [...name(`b${i}`), 0, ...uleb(helpers.length + i)]))),
    ...section(10, vector(bodies.map(body))),
  ]);
}

function testMemory() {
  return new WebAssembly.Memory({ address: 'i64', initial: 1n, maximum: BigInt(memoryMaximum), shared: true });
}

function makeArena(memory, options = {}) {
  return new GeneratedCodeArena({ memory, maxSlots: 8, maxBytes: 4096, ...options });
}

// These fixtures use only small, nonnegative signed i64 constants.
const constant = value => [0x42, ...uleb(value)];
const add = value => [...local0, ...constant(value), 0x7c];
const slotAt = address => [...constant(address), 0x29, 3, 0]; // i64.load, align 8, offset 0.
const tailIndirect = [0x13, 0, 0]; // return_call_indirect, type 0, table 0.
const tailTo = address => [...local0, ...slotAt(address), ...tailIndirect];

function countdown(address, result) {
  return [
    ...local0, 0x50, 0x04, i64, // if (frame == 0), result i64
    ...constant(result),
    0x05, // else
    ...local0, ...constant(1), 0x7d, // frame - 1
    ...slotAt(address), ...tailIndirect,
    0x0b,
  ];
}

test('tail-calls between published instances through the shared memory64 and table64', () => {
  const memory = testMemory();
  const arena = makeArena(memory, { maxSlots: 2 });
  const forward = arena.publish(generatedModule([countdown(0, 11)]), 1);
  const reverse = arena.publish(generatedModule([countdown(8, 29)]), 1);
  const slots = new DataView(memory.buffer);
  slots.setBigUint64(0, BigInt(reverse.firstSlot), true);
  slots.setBigUint64(8, BigInt(forward.firstSlot), true);

  assert.equal(arena.invoke(forward, 0, 0n), 11n);
  assert.equal(arena.invoke(forward, 0, 250_000n), 11n);
  assert.equal(arena.invoke(forward, 0, 250_001n), 29n);
  assert.equal(arena.invoke(reverse, 0, 250_001n), 11n);
  arena.close();
});

test('released slots trap immediately and an old lease cannot address a reused slot', () => {
  const memory = testMemory();
  const arena = makeArena(memory, { maxSlots: 2 });
  const jump = arena.publish(generatedModule([tailTo(0)]), 1);
  const slots = new DataView(memory.buffer);
  assert.throws(() => arena.invoke(jump, 0, 10n), WebAssembly.RuntimeError); // Reserved slot 0.

  const old = arena.publish(generatedModule([add(1)]), 1);
  slots.setBigUint64(0, BigInt(old.firstSlot), true);
  assert.equal(arena.invoke(jump, 0, 10n), 11n);
  assert.equal(arena.release({ ...old }), false);
  assert.throws(() => arena.invoke({ ...old }, 0, 10n));
  assert.equal(arena.release(old), true);
  assert.throws(() => arena.invoke(jump, 0, 10n), WebAssembly.RuntimeError);

  const replacement = arena.publish(generatedModule([add(2)]), 1);
  assert.equal(replacement.firstSlot, old.firstSlot);
  assert.equal(arena.release(old), false);
  assert.throws(() => arena.invoke(old, 0, 10n));
  assert.equal(arena.invoke(jump, 0, 10n), 12n);
  arena.close();
});

test('geometric growth keeps spare slots null and caps capacity at a non-power-of-two limit', () => {
  const memory = testMemory();
  const arena = makeArena(memory, { maxSlots: 10 });
  const observer = arena.publish(generatedModule([
    tailTo(0),
    [0xfc, 16, 0], // table.size 0
    [...local0, 0x25, 0, 0xd1, 0xad], // table.get 0, ref.is_null, i64.extend_i32_u
  ]), 3);
  const initialCapacity = arena.invoke(observer, 1, 0n);
  const leaf = generatedModule([add(1)]);
  const first = arena.publish(leaf, 1);
  assert.ok(arena.invoke(observer, 1, 0n) > BigInt(first.firstSlot + 1));
  const spare = first.firstSlot + 1;
  assert.equal(arena.invoke(observer, 2, BigInt(spare)), 1n);
  assert.throws(() => arena.invoke({ firstSlot: spare, functionCount: 1 }, 0, 0n));

  let last = first;
  for (let slot = first.firstSlot + 1; slot <= 10; ++slot) {
    last = arena.publish(leaf, 1);
    assert.equal(last.firstSlot, slot);
  }
  assert.ok(BigInt(last.firstSlot) >= initialCapacity);
  assert.equal(arena.invoke(observer, 1, 0n), 11n);
  assert.throws(() => arena.publish(leaf, 1), RangeError);

  new DataView(memory.buffer).setBigUint64(0, BigInt(last.firstSlot), true);
  assert.equal(arena.invoke(observer, 0, 10n), 11n);
  assert.equal(arena.release(last), true);
  assert.throws(() => arena.invoke(observer, 0, 10n), WebAssembly.RuntimeError);
  assert.throws(() => arena.publish(generatedModule([[0xff]]), 1), WebAssembly.CompileError);
  assert.equal(arena.invoke(observer, 2, BigInt(last.firstSlot)), 1n);
  const replacement = arena.publish(generatedModule([add(2)]), 1);
  assert.equal(replacement.firstSlot, last.firstSlot);
  assert.equal(arena.invoke(observer, 0, 10n), 12n);
  arena.close();
});

test('rejects wrong ABI, compilation and linking without consuming a slot or bytes', () => {
  const memory = testMemory();
  const leaf = generatedModule([add(4)]);
  const arena = makeArena(memory, { maxSlots: 2, maxBytes: 2 * leaf.byteLength });
  const retained = arena.publish(leaf, 1);

  const i32Block = generatedModule([local0], { valueType: i32 });
  assert.ok(WebAssembly.validate(i32Block), 'wrong block ABI is valid WebAssembly');
  assert.throws(() => arena.publish(i32Block, 1));
  assert.throws(() => arena.publish(generatedModule([[0xff]]), 1), WebAssembly.CompileError);
  const mismatchedMemory = generatedModule([add(8)], { maximum: memoryMaximum - 1 });
  assert.ok(WebAssembly.validate(mismatchedMemory), 'different memory limits are valid WebAssembly');
  assert.throws(() => arena.publish(mismatchedMemory, 1), WebAssembly.LinkError);

  assert.equal(arena.invoke(retained, 0, 7n), 11n);
  const next = arena.publish(leaf, 1);
  assert.equal(next.firstSlot, retained.firstSlot + 1);
  assert.throws(() => arena.invoke(next, 0, 7));
  assert.throws(() => arena.invoke(next, -1, 7n));
  assert.throws(() => arena.invoke(next, 1, 7n));
  assert.equal(arena.invoke(next, 0, -7n), -3n);
  arena.close();
});

test('enforces slot and live byte limits and reuses contiguous ranges', () => {
  const leaf = generatedModule([add(1)]);
  const pair = generatedModule([add(2), add(3)]);
  const triple = generatedModule([add(4), add(5), add(6)]);
  const arena = makeArena(testMemory(), { maxSlots: 3 });
  const top = arena.publish(leaf, 1);
  assert.equal(arena.release(top), true);
  const spanning = arena.publish(triple, 3);
  assert.equal(spanning.firstSlot, top.firstSlot);
  assert.equal(arena.release(spanning), true);

  const first = arena.publish(leaf, 1);
  const second = arena.publish(pair, 2);
  assert.equal(first.firstSlot, 1);
  assert.equal(second.firstSlot, first.firstSlot + 1);
  assert.equal(second.functionCount, 2);
  assert.equal(arena.invoke(second, 1, 20n), 23n);
  assert.throws(() => arena.publish(leaf, 1));
  assert.equal(arena.release(first), true);
  assert.throws(() => arena.publish(pair, 2));
  assert.equal(arena.release(second), true);
  const combined = arena.publish(triple, 3);
  assert.equal(combined.firstSlot, first.firstSlot);
  assert.equal(arena.invoke(combined, 2, 20n), 26n);
  arena.close();

  const bounded = makeArena(testMemory(), { maxBytes: leaf.byteLength });
  const one = bounded.publish(leaf, 1);
  assert.throws(() => bounded.publish(leaf, 1));
  assert.equal(bounded.release(one), true);
  assert.equal(bounded.publish(leaf, 1).firstSlot, one.firstSlot);
  bounded.close();
});

test('cannot release or close while a helper is running and clears the active state on throw', () => {
  const fault = new Error('helper failed');
  let entry;
  let other;
  const probe = frame => {
    assert.equal(arena.release(entry), false);
    assert.equal(arena.release(other), false);
    assert.throws(() => arena.close());
    if (frame === 0n) throw fault;
    return frame + 4n;
  };
  const arena = makeArena(testMemory(), { helpers: { probe } });
  const callsProbe = generatedModule([[...local0, 0x10, 0]], { helpers: ['probe'] });
  entry = arena.publish(callsProbe, 1);
  other = arena.publish(generatedModule([add(1)]), 1);

  assert.equal(arena.invoke(entry, 0, 9n), 13n);
  assert.throws(() => arena.invoke(entry, 0, 0n), error => error === fault);
  assert.equal(arena.release(entry), true);
  assert.equal(arena.invoke(other, 0, 9n), 10n);
  arena.close();
  arena.close();
  assert.equal(arena.release(other), false);
  assert.throws(() => arena.invoke(other, 0, 9n));
  assert.throws(() => arena.publish(callsProbe, 1));
});

test('instance retirement waits for nested calls across arenas to finish', () => {
  const memory = testMemory();
  let inner;
  const owner = createGeneratedCodeImports({
    memory,
    maxArenas: 2,
    maxSlots: 4,
    maxBytes: 4096,
    helpers: {
      replace(frame) {
        owner.retire();
        assert.equal(host.create(), 0);
        assert.throws(() => host.invoke(inner, 0, 0, frame), TypeError);
        return frame;
      },
      enter(frame) {
        return host.invoke(inner, 0, 0, frame);
      },
    },
  });
  const host = owner.imports.wasm_code_arena;
  const outer = host.create();
  inner = host.create();
  function publish(id, generation, module) {
    const address = 256;
    new Uint8Array(memory.buffer).set(module, address);
    const slot = host.publish(id, generation, BigInt(address), BigInt(module.byteLength), 1);
    assert.ok(slot > 0n);
    return slot;
  }
  publish(inner, 0, generatedModule([[...local0, 0x10, 0]], { helpers: ['replace'] }));
  const leaf = publish(outer, 0, generatedModule([add(4)]));
  new DataView(memory.buffer).setBigUint64(0, leaf, true);
  publish(outer, 1, generatedModule([[...local0, 0x10, 0, 0x1a, ...tailTo(0)]], { helpers: ['enter'] }));

  // The outer call still reaches a Wasm tail target after the inner call retires.
  assert.equal(host.invoke(outer, 1, 0, 7n), 11n);
  assert.equal(host.release(outer, 0), 0);
  assert.equal(host.destroy(inner), 0);
  assert.throws(() => host.invoke(outer, 1, 0, 7n), TypeError);
  owner.close();
});

test('GeneratedCodeImports 1-entry MRU arena cache handles repeated invoke, release, destroy, and retire', () => {
  const memory = testMemory();
  const owner = createGeneratedCodeImports({
    memory,
    maxArenas: 2,
    maxSlots: 4,
    maxBytes: 4096,
    helpers: {},
  });
  const host = owner.imports.wasm_code_arena;
  const a1 = host.create();
  const a2 = host.create();
  assert.ok(a1 > 0 && a2 > 0);

  const mod1 = generatedModule([add(5)]);
  const mod2 = generatedModule([add(9)]);
  new Uint8Array(memory.buffer).set(mod1, 256);
  new Uint8Array(memory.buffer).set(mod2, 512);
  assert.ok(host.publish(a1, 0, 256n, BigInt(mod1.byteLength), 1) > 0n);
  assert.ok(host.publish(a2, 0, 512n, BigInt(mod2.byteLength), 1) > 0n);

  for (let i = 0; i < 8; i++) {
    assert.equal(host.invoke(a1, 0, 0, BigInt(i)), BigInt(i + 5));
  }
  assert.equal(host.invoke(a2, 0, 0, 10n), 19n);
  assert.equal(host.release(a2, 0), 1);
  assert.throws(() => host.invoke(a2, 0, 0, 10n), TypeError);
  assert.equal(host.destroy(a2), 1);
  assert.equal(host.invoke(a1, 0, 0, 10n), 15n);

  owner.retire();
  assert.throws(() => host.invoke(a1, 0, 0, 10n), TypeError);
  owner.close();
});

test('1-entry MRU lease cache accelerates repeated invokes and invalidates on release/close', () => {
  const arena = makeArena(testMemory(), { maxSlots: 4 });
  const a = arena.publish(generatedModule([add(3)]), 1);
  const b = arena.publish(generatedModule([add(7)]), 1);

  for (let i = 0; i < 10; i++) {
    assert.equal(arena.invoke(a, 0, BigInt(i)), BigInt(i + 3));
  }
  assert.equal(arena.invoke(b, 0, 5n), 12n);
  assert.equal(arena.release(b), true);
  assert.throws(() => arena.invoke(b, 0, 5n), TypeError);
  assert.equal(arena.invoke(a, 0, 5n), 8n);
  arena.close();
  assert.throws(() => arena.invoke(a, 0, 5n), Error);
});

test('GeneratedCodeModule validates multi-digit block exports (b0..b11) and rejects bad exports', () => {
  const arena = makeArena(testMemory(), { maxSlots: 16 });
  const blocks = Array.from({ length: 12 }, (_, i) => add(i + 1));
  const multi = generatedModule(blocks);
  const lease = arena.publish(multi, 12);
  assert.equal(arena.invoke(lease, 0, 10n), 11n);
  assert.equal(arena.invoke(lease, 10, 10n), 21n);
  assert.equal(arena.invoke(lease, 11, 10n), 22n);
  arena.release(lease);

  // Corrupt export name "b0" -> "c0"
  const bad = new Uint8Array(multi);
  const idx = bad.findIndex((v, i) => v === 0x62 && bad[i + 1] === 0x30);
  assert.ok(idx > 0);
  bad[idx] = 0x63;
  assert.throws(() => arena.publish(bad, 12), TypeError);
  arena.close();
});

test('GeneratedCodeModule accepts internal non-exported helper definitions while enforcing exported block ABI', () => {
  // Hand-craft a minimal valid module with 1 exported block b0 (type 0: (i64)->i64)
  // that calls internal helper 1 (type 1: (i64)->i64).
  const mod = new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    // Type section (id=1): 2 types, both (i64)->i64
    0x01, 0x0b, 0x02,
    0x60, 0x01, 0x7e, 0x01, 0x7e,
    0x60, 0x01, 0x7e, 0x01, 0x7e,
    // Import section (id=2): 2 imports (env.memory, env.__indirect_function_table)
    0x02, 0x33, 0x02,
    0x03, 0x65, 0x6e, 0x76, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x07, 0x00, 0x80, 0x08,
    0x03, 0x65, 0x6e, 0x76, 0x19, 0x5f, 0x5f, 0x69, 0x6e, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x5f,
    0x66, 0x75, 0x6e, 0x63, 0x74, 0x69, 0x6f, 0x6e, 0x5f, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x04, 0x00,
    // Function section (id=3): 2 definitions (type 0, type 1)
    0x03, 0x03, 0x02, 0x00, 0x01,
    // Export section (id=7): 1 export "b0" -> func 0
    0x07, 0x06, 0x01, 0x02, 0x62, 0x30, 0x00, 0x00,
    // Code section (id=10): func 0 calls func 1; func 1 adds 7
    0x0a, 0x10, 0x02,
    0x06, 0x00, 0x20, 0x00, 0x10, 0x01, 0x0b,
    0x07, 0x00, 0x20, 0x00, 0x42, 0x07, 0x7c, 0x0b,
  ]);
  const arena = makeArena(testMemory(), { maxSlots: 8 });
  const lease = arena.publish(mod, 1);
  assert.equal(arena.invoke(lease, 0, 10n), 17n);
  arena.release(lease);
  arena.close();
});

test('GeneratedCodeArena three-way free-list coalescing and tail reclaim', () => {
  const arena = makeArena(testMemory(), { maxSlots: 6 });
  const mod1 = generatedModule([add(1)]);
  const mod2 = generatedModule([add(2)]);

  const a = arena.publish(mod1, 1);
  const b = arena.publish(mod1, 1);
  const c = arena.publish(mod1, 1);
  const d = arena.publish(mod1, 1);
  assert.equal(a.firstSlot, 1);
  assert.equal(b.firstSlot, 2);
  assert.equal(c.firstSlot, 3);
  assert.equal(d.firstSlot, 4);

  // Release a and c first (non-adjacent), then b to trigger three-way merge [1..4)
  assert.equal(arena.release(a), true);
  assert.equal(arena.release(c), true);
  assert.equal(arena.release(b), true);

  // Merged 3-slot range [1..4) satisfies a 3-block publish at slot 1
  const triple = arena.publish(generatedModule([add(10), add(20), add(30)]), 3);
  assert.equal(triple.firstSlot, 1);
  assert.equal(arena.invoke(triple, 2, 5n), 35n);

  // Release d then triple -> tail reclaim resets nextSlot back to 1
  assert.equal(arena.release(d), true);
  assert.equal(arena.release(triple), true);
  const full = arena.publish(mod2, 1);
  assert.equal(full.firstSlot, 1);
  arena.release(full);
  arena.close();
});

test('GeneratedCodeArena multi-growth stress and publish rollback preserve slots, bytes, and live leases', () => {
  const memory = testMemory();
  const leaf = generatedModule([add(1)]);
  const pair = generatedModule([add(2), add(3)]);
  const badAbi = generatedModule([local0], { valueType: i32 });
  const badCompile = generatedModule([[0xff]]);
  const badLink = generatedModule([add(4)], { maximum: memoryMaximum - 1 });

  const arena = makeArena(memory, { maxSlots: 24, maxBytes: 24 * leaf.byteLength });
  const leases = [];

  // Grow table across multiple doublings while injecting failing publish() calls
  for (let i = 0; i < 8; i++) {
    const l = arena.publish(leaf, 1);
    leases.push(l);
    assert.throws(() => arena.publish(badAbi, 1), TypeError);
    assert.throws(() => arena.publish(badCompile, 1), WebAssembly.CompileError);
    assert.throws(() => arena.publish(badLink, 1), WebAssembly.LinkError);
    const p = arena.publish(pair, 2);
    assert.equal(p.firstSlot, l.firstSlot + 1);
    leases.push(p);
  }

  // 8 * (1 + 2) = 24 slots used; next publish must fail with RangeError without side effects
  assert.throws(() => arena.publish(leaf, 1), RangeError);

  // Verify every live lease across all grown table regions still executes accurately
  for (let i = 0; i < leases.length; i++) {
    const lease = leases[i];
    if (lease.functionCount === 1) {
      assert.equal(arena.invoke(lease, 0, 10n), 11n);
    } else {
      assert.equal(arena.invoke(lease, 0, 10n), 12n);
      assert.equal(arena.invoke(lease, 1, 10n), 13n);
    }
  }

  // Release middle pair, verify rollback on oversized 3-block publish, then reuse exact 2-slot gap
  const releasedPair = leases[5];
  assert.equal(releasedPair.functionCount, 2);
  assert.equal(arena.release(releasedPair), true);
  assert.throws(() => arena.publish(generatedModule([add(1), add(2), add(3)]), 3), RangeError);
  const reused = arena.publish(pair, 2);
  assert.equal(reused.firstSlot, releasedPair.firstSlot);
  assert.equal(arena.invoke(reused, 1, 7n), 10n);

  arena.release(reused);
  for (let i = 0; i < leases.length; i++) {
    if (i !== 5) {
      assert.equal(arena.release(leases[i]), true);
    }
  }
  arena.close();
});

test('GeneratedCodeImports + GeneratedCodeArena multi-round teardown releases leases and blocks post-retire ops', () => {
  const mod = generatedModule([add(11)]);
  for (let round = 0; round < 3; round++) {
    const memory = testMemory();
    const owner = createGeneratedCodeImports({
      memory,
      maxArenas: 2,
      maxSlots: 8,
      maxBytes: 4096,
      helpers: {},
    });
    const host = owner.imports.wasm_code_arena;
    const a1 = host.create();
    const a2 = host.create();
    assert.ok(a1 > 0 && a2 > 0);
    new Uint8Array(memory.buffer).set(mod, 256);
    assert.ok(host.publish(a1, 0, 256n, BigInt(mod.byteLength), 1) > 0n);
    assert.ok(host.publish(a2, 0, 256n, BigInt(mod.byteLength), 1) > 0n);
    assert.equal(host.invoke(a1, 0, 0, 5n), 16n);
    assert.equal(host.invoke(a2, 0, 0, 6n), 17n);

    assert.equal(host.destroy(a1), 1);
    assert.equal(host.destroy(a1), 0);
    assert.throws(() => host.invoke(a1, 0, 0, 5n), TypeError);

    owner.retire();
    owner.close(); // idempotent
    assert.equal(host.create(), 0);
    assert.equal(host.publish(a2, 1, 256n, BigInt(mod.byteLength), 1), 0n);
    assert.equal(host.release(a2, 0), 0);
    assert.equal(host.destroy(a2), 0);
    assert.throws(() => host.invoke(a2, 0, 0, 6n), TypeError);
  }
});

test('GeneratedCodeImports guards detached memory on publish, supports destroy/recreate rounds, and defers retire cleanup across active invoke', () => {
  const memory = testMemory();
  let owner;
  let host;
  let insideRetireObserved = false;

  const mod = generatedModule([[...local0, 0x10, 0]], { helpers: ['helper'] });
  owner = createGeneratedCodeImports({
    memory,
    maxArenas: 1,
    maxSlots: 8,
    maxBytes: 4096,
    helpers: {
      helper(frame) {
        // Retire mid-invocation: nested ops must fail cleanly while active invoke unwinds
        owner.retire();
        insideRetireObserved =
          host.create() === 0 &&
          host.publish(1, 9, 256n, BigInt(mod.byteLength), 1) === 0n &&
          host.release(1, 0) === 0 &&
          host.destroy(1) === 0;
        assert.throws(() => owner.close(), /cannot close generated code imports during invocation/);
        return frame + 1n;
      },
    },
  });
  host = owner.imports.wasm_code_arena;

  // Round 1: create -> publish -> release -> destroy -> recreate within maxArenas=1
  const a1 = host.create();
  assert.equal(a1, 1);
  assert.equal(host.create(), 0); // maxArenas=1 enforced
  new Uint8Array(memory.buffer).set(mod, 256);
  assert.ok(host.publish(a1, 0, 256n, BigInt(mod.byteLength), 1) > 0n);
  assert.equal(host.release(a1, 0), 1);
  assert.equal(host.release(a1, 0), 0);
  assert.equal(host.destroy(a1), 1);

  const a2 = host.create();
  assert.equal(a2, 2);
  assert.ok(host.publish(a2, 0, 256n, BigInt(mod.byteLength), 1) > 0n);

  // Detached/empty memory.buffer on publish returns 0n cleanly
  const origDesc = Object.getOwnPropertyDescriptor(WebAssembly.Memory.prototype, 'buffer');
  let detached = false;
  Object.defineProperty(memory, 'buffer', {
    get() {
      return detached ? new ArrayBuffer(0) : origDesc.get.call(this);
    },
  });
  detached = true;
  assert.equal(host.publish(a2, 1, 256n, BigInt(mod.byteLength), 1), 0n);
  detached = false;

  // Invoke triggers retire() mid-call; cleanup completes once invoke returns
  assert.equal(host.invoke(a2, 0, 0, 41n), 42n);
  assert.equal(insideRetireObserved, true);
  assert.throws(() => host.invoke(a2, 0, 0, 41n), TypeError);
  owner.close(); // idempotent after deferred retire cleanup
});

test('GeneratedCodeArena getStats(), retire() deferred close during invoke, and post-retire publish rejection', () => {
  const memory = testMemory();
  let arena;
  let retiredInsideHelper = false;
  const mod = generatedModule([[...local0, 0x10, 0]], { helpers: ['helper'] });
  const leaf = generatedModule([add(5)]);

  arena = new GeneratedCodeArena({
    memory,
    maxSlots: 8,
    maxBytes: 4096,
    helpers: {
      helper(frame) {
        arena.retire();
        retiredInsideHelper = arena.getStats().retired && !arena.getStats().closed;
        assert.throws(() => arena.publish(leaf, 1), /closed/);
        assert.throws(() => arena.close(), /during invocation/);
        return frame + 10n;
      },
    },
  });

  const s0 = arena.getStats();
  assert.equal(s0.liveLeases, 0);
  assert.equal(s0.liveBytes, 0);
  assert.equal(s0.retired, false);
  assert.equal(s0.closed, false);

  const lease = arena.publish(mod, 1);
  const s1 = arena.getStats();
  assert.equal(s1.liveLeases, 1);
  assert.equal(s1.liveBytes, mod.byteLength);

  // invoke triggers arena.retire(), which defers close() until invoke() returns
  assert.equal(arena.invoke(lease, 0, 5n), 15n);
  assert.equal(retiredInsideHelper, true);

  const s2 = arena.getStats();
  assert.equal(s2.retired, true);
  assert.equal(s2.closed, true);
  assert.equal(s2.liveLeases, 0);
  assert.equal(s2.liveBytes, 0);
  assert.equal(s2.publishCount, 1);
  assert.equal(s2.publishFailures, 0);
  assert.equal(s2.releaseCount, 0);
  assert.ok(s2.totalPublishMs >= 0);
  assert.ok(s2.avgPublishMs >= 0);
  assert.equal(s2.codeCacheStats, null);

  // Idempotent retire/close and post-close publish rejection
  arena.retire();
  arena.close();
  assert.throws(() => arena.publish(leaf, 1), /closed/);
});

test('GeneratedCodeArena tracks publishFailures, releaseCount, and codeCacheStats lifecycle', () => {
  const memory = testMemory();
  const codeCache = {
    hits: 0,
    misses: 0,
    getOrCompile(bytes, opts) {
      this.misses++;
      const owned = opts?.takeOwnership ? bytes : new Uint8Array(bytes);
      opts?.beforeCompile?.(owned);
      return new WebAssembly.Module(owned);
    },
    getStats() {
      return { hits: this.hits, misses: this.misses };
    },
  };
  const arena = new GeneratedCodeArena({ memory, maxSlots: 4, maxBytes: 4096, codeCache });
  const leaf = generatedModule([add(7)]);

  const lease = arena.publish(leaf, 1);
  assert.throws(() => arena.publish(new Uint8Array([0x00, 0x01, 0x02, 0x03]), 1));
  assert.equal(arena.release(lease), true);

  const stats = arena.getStats();
  assert.equal(stats.publishCount, 1);
  assert.equal(stats.publishFailures, 1);
  assert.equal(stats.releaseCount, 1);
  assert.ok(stats.totalPublishMs >= 0);
  assert.deepEqual(stats.codeCacheStats, { hits: 0, misses: 2 });

  arena.close();
  assert.equal(arena.getStats().codeCacheStats, null);
});

test('GeneratedCodeImports handles memory.grow() view refresh, arena-full rollback, codeCache zero-copy hits, and multi-round retire', async () => {
  const { createPersistentCodeCache } = await import('../Source/Interface/Utils/PersistentCodeCache.mjs');
  const codeCache = createPersistentCodeCache({ maxEntries: 16 });
  await codeCache.ready;

  const memory = testMemory(); // initial: 1 page (64 KiB)
  const mod = generatedModule([add(9)]);

  // Round 1: grow memory to 2 pages, publish into page 2, hit arena-full, then retire
  const g1 = createGeneratedCodeImports({
    memory,
    maxSlots: 2,
    maxBytes: mod.byteLength * 2,
    maxArenas: 1,
    codeCache,
  });
  const h1 = g1.imports.wasm_code_arena;
  const a1 = h1.create();
  assert.equal(a1, 1);

  memory.grow(1n); // now 128 KiB; place module at offset 65536 (in newly grown page)
  new Uint8Array(memory.buffer).set(mod, 65536);
  const slot1 = h1.publish(a1, 1, 65536n, BigInt(mod.byteLength), 1);
  assert.equal(slot1, 1n);
  assert.equal(h1.invoke(a1, 1, 0, 10n), 19n);

  // Second publish hits codeCache zero-copy
  const slot2 = h1.publish(a1, 2, 65536n, BigInt(mod.byteLength), 1);
  assert.equal(slot2, 2n);
  assert.equal(codeCache.getStats().hits, 1);
  assert.equal(codeCache.getStats().misses, 1);

  // Arena full (maxSlots=2): 3rd publish returns 0n without disturbing existing leases
  assert.equal(h1.publish(a1, 3, 65536n, BigInt(mod.byteLength), 1), 0n);
  assert.equal(h1.invoke(a1, 1, 0, 10n), 19n);
  assert.equal(h1.invoke(a1, 2, 0, 11n), 20n);

  // Invalid module in grown page rolls back cleanly (returns 0n)
  new Uint8Array(memory.buffer).set([0x00, 0x01, 0x02, 0x03], 70000);
  assert.equal(h1.publish(a1, 4, 70000n, 4n, 1), 0n);

  g1.retire();
  assert.throws(() => h1.invoke(a1, 1, 0, 10n), TypeError);

  // Round 2: fresh GeneratedCodeImports sharing same codeCache gets immediate hit
  const g2 = createGeneratedCodeImports({
    memory,
    maxSlots: 2,
    maxBytes: mod.byteLength * 2,
    maxArenas: 1,
    codeCache,
  });
  const h2 = g2.imports.wasm_code_arena;
  const a2 = h2.create();
  assert.equal(h2.publish(a2, 1, 65536n, BigInt(mod.byteLength), 1), 1n);
  assert.equal(h2.invoke(a2, 1, 0, 20n), 29n);
  assert.equal(codeCache.getStats().hits, 2);
  assert.equal(codeCache.getStats().misses, 1);

  g2.retire();
  await codeCache.close();
});

test('GeneratedCodeArena reuses cached beforeCompile options across varying functionCounts and keeps table dense across grows', async () => {
  const { createPersistentCodeCache } = await import('../Source/Interface/Utils/PersistentCodeCache.mjs');
  const seenOpts = [];
  const innerCache = createPersistentCodeCache({ maxEntries: 16 });
  await innerCache.ready;
  const wrappedCache = {
    getOrCompile(bytes, opts) {
      seenOpts.push(opts);
      return innerCache.getOrCompile(bytes, opts);
    },
    getStats: () => innerCache.getStats(),
  };

  const memory = testMemory();
  const arena = new GeneratedCodeArena({
    memory,
    maxSlots: 20,
    maxBytes: 16384,
    codeCache: wrappedCache,
  });

  const mod1 = generatedModule([add(1)]);
  const mod2 = generatedModule([add(2), add(3)]);
  const mod12 = generatedModule(Array.from({ length: 12 }, (_, i) => add(i + 1)));

  const l1 = arena.publish(mod1, 1);
  const l2 = arena.publish(mod2, 2);
  const l12 = arena.publish(mod12, 12);

  // Reused options object reference across all non-shared publishes
  assert.equal(seenOpts.length, 3);
  assert.equal(seenOpts[0], seenOpts[1]);
  assert.equal(seenOpts[1], seenOpts[2]);

  // Mismatched functionCount must fail validation and increment publishFailures without consuming slots
  assert.throws(() => arena.publish(mod1, 2));
  assert.equal(arena.getStats().publishFailures, 1);
  assert.equal(arena.getStats().nextSlot, 16);

  assert.equal(arena.invoke(l1, 0, 5n), 6n);
  assert.equal(arena.invoke(l2, 1, 5n), 8n);
  assert.equal(arena.invoke(l12, 11, 5n), 17n);

  arena.close();
  await innerCache.close();
});

test('GeneratedCodeImports recovers cleanly when codeCache.getOrCompile throws and allows retrying same generation key', () => {
  const memory = testMemory();
  const mod = generatedModule([add(4)]);
  let shouldThrow = true;
  const flakyCache = {
    getOrCompile(bytes, opts) {
      if (shouldThrow) throw new Error('transient codeCache failure');
      const owned = opts?.takeOwnership ? bytes : new Uint8Array(bytes);
      opts?.beforeCompile?.(owned);
      return new WebAssembly.Module(owned);
    },
    getStats: () => ({}),
  };

  const g = createGeneratedCodeImports({
    memory,
    maxSlots: 4,
    maxBytes: 4096,
    maxArenas: 1,
    codeCache: flakyCache,
  });
  const h = g.imports.wasm_code_arena;
  const a = h.create();
  new Uint8Array(memory.buffer).set(mod, 1024);

  // First publish with generation=1 fails inside codeCache -> returns 0n without advancing lastGeneration
  assert.equal(h.publish(a, 1, 1024n, BigInt(mod.byteLength), 1), 0n);
  assert.throws(() => h.invoke(a, 1, 0, 5n), TypeError);

  // Retrying the exact same generation=1 succeeds once codeCache recovers
  shouldThrow = false;
  assert.equal(h.publish(a, 1, 1024n, BigInt(mod.byteLength), 1), 1n);
  assert.equal(h.invoke(a, 1, 0, 5n), 9n);
  g.retire();
});

test('GeneratedCodeImports + GeneratedCodeArena preserve prewarm bytesSaved and hitRate consistency across codeCache evictions', async () => {
  const { createPersistentCodeCache, hashWasmBytes } = await import('../Source/Interface/Utils/PersistentCodeCache.mjs');
  const mod1 = generatedModule([add(10)]);
  const mod2 = generatedModule([add(20)]);
  const mod3 = generatedModule([add(30)]);
  const store = new Map([
    [hashWasmBytes(mod1), { hash: hashWasmBytes(mod1), abiKey: '', bytes: mod1 }],
  ]);

  const origIdb = globalThis.indexedDB;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null };
            let scheduled = false;
            const completeSoon = () => {
              if (!scheduled) {
                scheduled = true;
                queueMicrotask(() => tx.oncomplete?.());
              }
            };
            tx.objectStore = () => ({
              getAll() {
                const getReq = { result: [...store.values()], onsuccess: null, onerror: null };
                queueMicrotask(() => getReq.onsuccess?.());
                return getReq;
              },
              put(row) {
                store.set(row.hash, row);
                completeSoon();
              },
              delete(key) {
                store.delete(key);
                completeSoon();
              },
            });
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const codeCache = createPersistentCodeCache({ dbName: 'w141c-prewarm-evict', maxEntries: 2 });
    await codeCache.ready;
    assert.equal(codeCache.getStats().hydratedEntries, 1);

    const memory = testMemory();
    const arena = new GeneratedCodeArena({ memory, maxSlots: 8, maxBytes: 4096, codeCache });

    // Prewarm hit on mod1
    const l1 = arena.publish(mod1, 1);
    let cs = arena.getStats().codeCacheStats;
    assert.equal(cs.hits, 1);
    assert.equal(cs.misses, 0);
    assert.equal(cs.hitRate, 1);
    assert.equal(cs.bytesSaved, mod1.byteLength);

    // Misses on mod2 and mod3 trigger 1 LRU eviction (maxEntries=2) without losing bytesSaved
    arena.publish(mod2, 1);
    const l3 = arena.publish(mod3, 1);
    cs = arena.getStats().codeCacheStats;
    assert.equal(cs.hits, 1);
    assert.equal(cs.misses, 2);
    assert.equal(cs.evictions, 1);
    assert.equal(cs.hitRate, 1 / 3);
    assert.equal(cs.bytesSaved, mod1.byteLength);

    // Hit on mod3 updates hits, hitRate, and bytesSaved
    arena.publish(mod3, 1);
    cs = arena.getStats().codeCacheStats;
    assert.equal(cs.hits, 2);
    assert.equal(cs.misses, 2);
    assert.equal(cs.hitRate, 0.5);
    assert.equal(cs.bytesSaved, mod1.byteLength + mod3.byteLength);

    assert.equal(arena.invoke(l1, 0, 1n), 11n);
    assert.equal(arena.invoke(l3, 0, 1n), 31n);
    arena.close();
    await codeCache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test('GeneratedCodeImports + GeneratedCodeArena handle 10000+ published blocks with geometric table growth and full retire cleanup', async () => {
  const { createPersistentCodeCache } = await import('../Source/Interface/Utils/PersistentCodeCache.mjs');
  const codeCache = createPersistentCodeCache({ maxEntries: 16384, maxTotalBytes: 64 * 1024 * 1024 });
  await codeCache.ready;

  const memory = testMemory(); // 64 KiB
  const mods = [
    generatedModule([add(1)]),
    generatedModule([add(2)]),
    generatedModule([add(3)]),
    generatedModule([add(4)]),
  ];
  const modBytes = mods[0].byteLength;
  const g = createGeneratedCodeImports({
    memory,
    maxSlots: 16384,
    maxBytes: 128 * 1024 * 1024,
    maxArenas: 1,
    codeCache,
  });
  const h = g.imports.wasm_code_arena;
  const a = h.create();
  assert.equal(a, 1);

  for (let m = 0; m < mods.length; m++) {
    new Uint8Array(memory.buffer).set(mods[m], m * 256);
  }

  // Publish 5,000 blocks before memory.grow(), then 5,050 blocks after memory.grow() (total 10,050)
  for (let i = 0; i < 5000; i++) {
    const slot = h.publish(a, i + 1, BigInt((i & 3) * 256), BigInt(modBytes), 1);
    assert.equal(slot, BigInt(i + 1));
  }
  memory.grow(1n);
  for (let m = 0; m < mods.length; m++) {
    new Uint8Array(memory.buffer).set(mods[m], 65536 + m * 256);
  }
  for (let i = 5000; i < 10050; i++) {
    const slot = h.publish(a, i + 1, BigInt(65536 + (i & 3) * 256), BigInt(modBytes), 1);
    assert.equal(slot, BigInt(i + 1));
  }

  // Verify boundary invocations and release + slot reuse
  assert.equal(h.invoke(a, 1, 0, 10n), 11n);
  assert.equal(h.invoke(a, 5001, 0, 10n), 11n);
  assert.equal(h.invoke(a, 10050, 0, 10n), 12n);
  assert.equal(h.release(a, 5001), 1);
  assert.equal(h.publish(a, 10051, 65536n, BigInt(modBytes), 1), 5001n);
  assert.equal(h.invoke(a, 10051, 0, 20n), 21n);

  const cs = codeCache.getStats();
  assert.equal(cs.misses, 4);
  assert.equal(cs.hits, 10047);

  g.retire();
  assert.throws(() => h.invoke(a, 1, 0, 10n), TypeError);
  await codeCache.close();
});

test('GeneratedCodeArena tracks liveBytes/liveLeases and MRU invoke/release across multiple leases without record wrappers', () => {
  const memory = testMemory();
  const arena = makeArena(memory, { maxSlots: 8, maxBytes: 4096 });
  const modA = generatedModule([add(1)]);
  const modB = generatedModule([add(2)]);

  const l1 = arena.publish(modA, 1);
  const l2 = arena.publish(modB, 1);
  assert.equal(arena.getStats().liveLeases, 2);
  assert.equal(arena.getStats().liveBytes, modA.byteLength + modB.byteLength);

  // Non-MRU -> MRU -> Non-MRU invoke
  assert.equal(arena.invoke(l1, 0, 10n), 11n);
  assert.equal(arena.invoke(l1, 0, 10n), 11n);
  assert.equal(arena.invoke(l2, 0, 10n), 12n);

  // Release MRU lease l2, verify double-release returns false and invoke throws
  assert.equal(arena.release(l2), true);
  assert.equal(arena.release(l2), false);
  assert.throws(() => arena.invoke(l2, 0, 10n), TypeError);
  assert.equal(arena.getStats().liveLeases, 1);
  assert.equal(arena.getStats().liveBytes, modA.byteLength);

  // Remaining lease l1 still invokes and releases cleanly
  assert.equal(arena.invoke(l1, 0, 5n), 6n);
  assert.equal(arena.release(l1), true);
  assert.equal(arena.getStats().liveLeases, 0);
  assert.equal(arena.getStats().liveBytes, 0);
  arena.close();
});

test('GeneratedCodeArena release() binary-search coalesces adjacent/non-adjacent free ranges and compacts tail', () => {
  const memory = new WebAssembly.Memory({ initial: 1n, maximum: BigInt(memoryMaximum), shared: true, address: 'i64' });
  const arena = new GeneratedCodeArena({ memory, helpers: { h0: () => 0n }, maxSlots: 32, maxBytes: 64 * 1024 });
  const mod = generatedModule([[0x20, 0]]);

  // Allocate 5 consecutive 1-slot leases at slots 1..5
  const leases = Array.from({ length: 5 }, () => arena.publish(mod, 1));
  assert.deepEqual(leases.map(l => l.firstSlot), [1, 2, 3, 4, 5]);
  assert.equal(arena.getStats().nextSlot, 6);

  // Release 2 and 4 -> 2 non-adjacent free ranges
  assert.equal(arena.release(leases[1]), true);
  assert.equal(arena.release(leases[3]), true);
  assert.equal(arena.getStats().freeRanges, 2);

  // Release 3 -> merges prev (2) and next (4) into single range [2..4]
  assert.equal(arena.release(leases[2]), true);
  assert.equal(arena.getStats().freeRanges, 1);

  // Release 5 (tail) -> merges with [2..4] and compacts nextSlot back to 2
  assert.equal(arena.release(leases[4]), true);
  assert.equal(arena.getStats().freeRanges, 0);
  assert.equal(arena.getStats().nextSlot, 2);

  // Release 1 -> compacts nextSlot back to 1
  assert.equal(arena.release(leases[0]), true);
  assert.equal(arena.getStats().nextSlot, 1);

  arena.close();
});

test('GeneratedCodeArena multi-function publish/release reuses contiguous multi-slot ranges cleanly', () => {
  const memory = new WebAssembly.Memory({ initial: 1n, maximum: BigInt(memoryMaximum), shared: true, address: 'i64' });
  const arena = new GeneratedCodeArena({ memory, helpers: {}, maxSlots: 8, maxBytes: 64 * 1024 });
  const mod3 = generatedModule([
    [0x20, 0, 0x42, 1, 0x7c],
    [0x20, 0, 0x42, 2, 0x7c],
    [0x20, 0, 0x42, 3, 0x7c],
  ]);
  const mod2 = generatedModule([
    [0x20, 0, 0x42, 10, 0x7c],
    [0x20, 0, 0x42, 20, 0x7c],
  ]);

  const l1 = arena.publish(mod3, 3);
  const l2 = arena.publish(mod3, 3);
  assert.equal(l1.firstSlot, 1);
  assert.equal(l2.firstSlot, 4);

  assert.equal(arena.release(l1), true);
  // 2-function publish reuses slots 1..2 from the freed 3-slot range, leaving slot 3 free
  const l3 = arena.publish(mod2, 2);
  assert.equal(l3.firstSlot, 1);
  assert.equal(arena.invoke(l3, 0, 5n), 15n);
  assert.equal(arena.invoke(l3, 1, 5n), 25n);
  assert.equal(arena.invoke(l2, 2, 5n), 8n);

  arena.close();
});

test("inspectGeneratedCode validates >31 types (extraBlockTypes), multi-byte LEB128 counts, and rejects leading-zero/out-of-order exports and u32 overflow", async () => {
  const { inspectGeneratedCode } = await import("../Source/Interface/Utils/GeneratedCodeModule.mjs");
  // Build a module with 33 types where type 32 is (i64) -> i64 and types 0..31 are () -> ()
  const encodeU32 = (n) => {
    const out = [];
    let v = n >>> 0;
    do {
      let b = v & 0x7f;
      v >>>= 7;
      if (v > 0) b |= 0x80;
      out.push(b);
    } while (v > 0);
    return out;
  };
  const section = (id, payload) => [id, ...encodeU32(payload.length), ...payload];
  const ascii = (s) => [...encodeU32(s.length), ...Array.from(s, (c) => c.charCodeAt(0))];

  const typeEntries = [];
  for (let i = 0; i < 32; i++) {
    typeEntries.push(0x60, 0, 0); // () -> ()
  }
  typeEntries.push(0x60, 1, 0x7e, 1, 0x7e); // type 32: (i64) -> i64
  const typeSec = section(1, [33, ...typeEntries]);

  const importSec = section(2, [
    2,
    ...ascii("env"), ...ascii("memory"), 2, 7, 0, 1,
    ...ascii("env"), ...ascii("__indirect_function_table"), 1, 0x70, 4, 0,
  ]);
  // 12 functions all using type 32 (exercises b0..b9 and b10..b11)
  const funcCount = 12;
  const funcSec = section(3, [funcCount, ...Array(funcCount).fill(32)]);
  const exportPayload = [funcCount];
  for (let i = 0; i < funcCount; i++) {
    exportPayload.push(...ascii(`b${i}`), 0, i);
  }
  const exportSec = section(7, exportPayload);
  const codePayload = [funcCount];
  for (let i = 0; i < funcCount; i++) {
    codePayload.push(4, 0, 0x20, 0, 0x0b); // local.get 0; end
  }
  const codeSec = section(10, codePayload);

  const validMod = new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, ...typeSec, ...importSec, ...funcSec, ...exportSec, ...codeSec]);
  // Must pass without throwing
  inspectGeneratedCode(validMod, funcCount);

  // Reject non-(i64)->i64 type index (type 0 is () -> ())
  const badTypeFuncSec = section(3, [1, 0]);
  const badTypeMod = new Uint8Array([
    0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...typeSec, ...importSec, ...badTypeFuncSec,
    ...section(7, [1, ...ascii("b0"), 0, 0]),
    ...section(10, [1, 4, 0, 0x20, 0, 0x0b]),
  ]);
  assert.throws(() => inspectGeneratedCode(badTypeMod, 1), /expected the \(i64\) -> i64 block ABI/);

  // Reject leading-zero export name "b01"
  const badExportSec = section(7, [2, ...ascii("b0"), 0, 0, ...ascii("b01"), 0, 1]);
  const badExportMod = new Uint8Array([
    0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...typeSec, ...importSec, ...section(3, [2, 32, 32]), ...badExportSec,
    ...section(10, [2, 4, 0, 0x20, 0, 0x0b, 4, 0, 0x20, 0, 0x0b]),
  ]);
  assert.throws(() => inspectGeneratedCode(badExportMod, 2), /unexpected block export/);

  // Reject u32 overflow in section length (5th LEB128 byte > 15)
  const overflowMod = new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, 1, 0x80, 0x80, 0x80, 0x80, 0x10]);
  assert.throws(() => inspectGeneratedCode(overflowMod, 1), /u32 overflow/);
});

test("GeneratedCodeArena single-slot release fast-path coalesces free ranges and close() drops all arena refs", () => {
  const memory = new WebAssembly.Memory({ address: "i64", initial: 1n, maximum: 2n, shared: true });
  const arena = new GeneratedCodeArena({ memory, maxSlots: 8, maxBytes: 4096 });
  const m1 = generatedModule([[0x20, 0, 0x42, 1, 0x7c]]);
  const m2 = generatedModule([[0x20, 0, 0x42, 2, 0x7c]]);
  const m3 = generatedModule([[0x20, 0, 0x42, 3, 0x7c]]);

  const l1 = arena.publish(m1, 1);
  const l2 = arena.publish(m2, 1);
  const l3 = arena.publish(m3, 1);
  assert.equal(l1.firstSlot, 1);
  assert.equal(l2.firstSlot, 2);
  assert.equal(l3.firstSlot, 3);

  // Release slot 1, then slot 3 (tail reclaim -> nextSlot=3), then slot 2 (tail reclaim -> nextSlot=1)
  assert.equal(arena.release(l1), true);
  assert.equal(arena.release(l3), true);
  assert.equal(arena.getStats().nextSlot, 3);
  assert.equal(arena.release(l2), true);
  assert.equal(arena.getStats().nextSlot, 1);
  assert.equal(arena.getStats().freeRanges, 0);
  assert.equal(arena.getStats().liveBytes, 0);

  arena.close();
  assert.equal(arena.getStats().closed, true);
});

test("GeneratedCodeArena balances gcNudger onCompile/onRelease when instantiation fails and defers retire() until invoke completes", () => {
  const memory = testMemory();
  let compiles = 0;
  let releases = 0;
  const fakeNudger = {
    onCompile() {
      compiles++;
    },
    onRelease() {
      releases++;
    },
    getStats() {
      return { compiles, releases };
    },
  };
  let arena;
  arena = new GeneratedCodeArena({
    memory,
    helpers: {
      defer_retire() {
        arena.retire();
        assert.equal(arena.getStats().retired, true);
        assert.equal(arena.getStats().closed, false);
        return 0n;
      },
    },
    maxSlots: 4,
    maxBytes: 4096,
    gcNudger: fakeNudger,
  });

  // Missing helper import triggers WebAssembly.LinkError during instantiation after onCompile().
  const missingHelperMod = generatedModule([[0x20, 0]], { helpers: ["missing_helper"] });
  assert.throws(() => arena.publish(missingHelperMod, 1), WebAssembly.LinkError);
  assert.equal(compiles, 1);
  assert.equal(releases, 1);
  assert.equal(arena.getStats().publishFailures, 1);
  assert.equal(arena.getStats().liveLeases, 0);

  // Calling retire() inside an active invoke() defers close() until invoke() returns.
  const callHelperMod = generatedModule([[0x20, 0, 0x10, 0, 0x1a, 0x20, 0]], { helpers: ["defer_retire"] });
  const lease = arena.publish(callHelperMod, 1);
  assert.equal(compiles, 2);
  assert.equal(releases, 2);
  assert.equal(arena.invoke(lease, 0, 42n), 42n);
  assert.equal(arena.getStats().closed, true);
  assert.equal(arena.getStats().gcStats, null);
});

test('GeneratedCodeArena and PersistentCodeCache getStats() expose totalPublishMs, totalHashMs, and totalInstantiateMs', async () => {
  const { createPersistentCodeCache } = await import('../Source/Interface/Utils/PersistentCodeCache.mjs');
  const memory = new WebAssembly.Memory({ initial: 1n, maximum: 1n, shared: true, address: 'i64' });
  const codeCache = createPersistentCodeCache({ maxEntries: 16 });
  await codeCache.ready;

  const arena = new GeneratedCodeArena({
    memory,
    helpers: {},
    maxSlots: 8,
    maxBytes: 4096,
    codeCache,
  });

  const modBytes = generatedModule([[0x20, 0]]);
  const lease1 = arena.publish(modBytes, 1);
  const lease2 = arena.publish(modBytes, 1);
  assert.ok(lease1);
  assert.ok(lease2);

  const cStats = codeCache.getStats();
  assert.equal(typeof cStats.totalHashMs, 'number');
  assert.ok(cStats.totalHashMs >= 0);

  const aStats = arena.getStats();
  assert.equal(aStats.publishCount, 2);
  assert.equal(typeof aStats.totalPublishMs, 'number');
  assert.ok(aStats.totalPublishMs >= 0);
  assert.equal(typeof aStats.totalHashMs, 'number');
  assert.ok(aStats.totalHashMs >= cStats.totalHashMs);
  assert.equal(typeof aStats.totalInstantiateMs, 'number');
  assert.ok(aStats.totalInstantiateMs >= 0);

  arena.close();
  await codeCache.close();
});
