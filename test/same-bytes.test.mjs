// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Wasys contributors
import assert from 'node:assert/strict';
import test from 'node:test';

test('browser byte comparison honors view bounds and every differing byte', async () => {
  // Select the browser path at module initialization in this isolated test file.
  const saved = globalThis.Buffer;
  let sameBytes;
  try {
    globalThis.Buffer = undefined;
    ({sameBytes} = await import('../runtime/same-bytes.mjs?browser'));
  } finally {
    globalThis.Buffer = saved;
  }
  for (const length of [0, 511, 512, 513, 527, 960, 4096]) {
    const left = new Uint8Array(new SharedArrayBuffer(length + 9), 3, length);
    const right = new Uint8Array(new ArrayBuffer(length + 11), 5, length);
    new Uint8Array(left.buffer).fill(0xff);
    for (let i = 0; i < length; ++i) left[i] = i * 31;
    right.set(left);
    assert(sameBytes(left, right));
    if (length) assert(!sameBytes(left, right.subarray(1)));
    for (let i = 0; i < length; ++i) {
      left[i] ^= 0x80;
      assert(!sameBytes(left, right), `missed byte ${i} in ${length}`);
      left[i] ^= 0x80;
    }
  }
});
