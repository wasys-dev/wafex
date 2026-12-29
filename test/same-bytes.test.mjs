// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Wasys contributors
import assert from 'node:assert/strict';
import test from 'node:test';

test('browser byte comparison honors view bounds and every differing byte', async () => {
  // Select the browser path at module initialization in this isolated test file.
  const saved = globalThis.Buffer;
  let sameBytes, comparisonView, sameViews;
  try {
    globalThis.Buffer = undefined;
    ({sameBytes, comparisonView, sameViews} = await import('../runtime/same-bytes.mjs?browser'));
  } finally {
    globalThis.Buffer = saved;
  }
  for (const length of [0, 511, 512, 513, 527, 960, 4096]) {
    const left = new Uint8Array(new SharedArrayBuffer(length + 9), 3, length);
    const right = new Uint8Array(new ArrayBuffer(length + 11), 5, length);
    new Uint8Array(left.buffer).fill(0xff);
    for (let i = 0; i < length; ++i) left[i] = i * 31;
    right.set(left);
    const x = comparisonView(left), y = comparisonView(right);
    if (length >= 512) assert(sameViews(x, y));
    else assert.equal(x, null);
    assert(sameBytes(left, right));
    if (length) assert(!sameBytes(left, right.subarray(1)));
    for (let i = 0; i < length; ++i) {
      left[i] ^= 0x80;
      if (x) assert(!sameViews(x, y), `reused views missed byte ${i} in ${length}`);
      assert(!sameBytes(left, right), `missed byte ${i} in ${length}`);
      left[i] ^= 0x80;
    }
  }
});

test('browser memo rechecks bytes after staging moves, buffer replacement and growth', async () => {
  const saved = globalThis.Buffer;
  let createLinkedMemo;
  try {
    globalThis.Buffer = undefined;
    ({createLinkedMemo} = await import('../runtime/linked-memo.mjs'));
  } finally {
    globalThis.Buffer = saved;
  }
  const fresh = () => new WebAssembly.Memory({initial:1, maximum:2, shared:true});
  let memory = fresh(), compiles = 0;
  const {imports, snapshot} = createLinkedMemo({
    compile_snapshot(pc, ptr, length, count, out) {
      ++compiles;
      const data = new DataView(memory.buffer);
      data.setUint32(count, 1, true);
      data.setUint8(out, data.getUint8(ptr + length - 1));
      return 8;
    },
    take_consumed_bytes() { return 1; },
  }, () => memory, {singleStepExactBytes:true});
  function run(ptr, value, expectedCompiles) {
    const data = new Uint8Array(memory.buffer);
    data[ptr + 960] = value;
    data[4096] = 0;
    assert.equal(imports.compile_snapshot(0x1000n, ptr, 961, 3072, 4096, 8, 1), 8);
    assert.equal(data[4096], value);
    assert.equal(compiles, expectedCompiles);
  }
  run(1, 7, 1);
  run(1, 7, 1);
  run(1027, 8, 2);
  run(1027, 9, 3);
  memory = fresh();
  run(1027, 10, 4);
  memory.grow(1);
  run(1027, 10, 5);
  run(1027, 10, 5);
  snapshot.clear();
  run(1, 11, 6);
});
