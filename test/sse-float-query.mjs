// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';

export function createSSEFloatImports({ query, memory, frameBase, mxcsrOffset }) {
  const expectedFrame = BigInt(frameBase);
  assert.ok(Number.isSafeInteger(frameBase) && frameBase >= 0);
  assert.ok(Number.isSafeInteger(mxcsrOffset) && mxcsrOffset >= 0);
  let pending;
  const imports = {};
  for (const width of [32, 64]) {
    const prefix = `FEXWasmSSEFloat${width}`;
    imports[`${prefix}Low`] = (frame, operation, left, right) => {
      assert.equal(frame, expectedFrame);
      assert.equal(pending, undefined, 'each SSE result must be consumed once');
      assert.ok(Number.isInteger(operation) && operation >= 0 && operation <= 4);
      assert.equal(typeof left, 'bigint');
      assert.equal(typeof right, 'bigint');
      const offset = frameBase + mxcsrOffset;
      assert.ok(offset + 4 <= memory.buffer.byteLength);
      const view = new DataView(memory.buffer);
      const control = view.getUint32(offset, true);
      const response = query([
        '--sse-float-query', String(width), String(operation), String(control),
        `0x${BigInt.asUintN(64, left).toString(16)}`, `0x${BigInt.asUintN(64, right).toString(16)}`,
      ], 'SSE arithmetic');
      assert.equal(typeof response.result, 'string');
      const result = BigInt(response.result);
      assert.ok(result >= 0n && result < (1n << BigInt(width)));
      assert.ok(Number.isInteger(response.flags) && response.flags >= 0 && response.flags <= 63);
      assert.equal(response.mxcsr, control | response.flags, 'SSE helper must preserve existing control and sticky flags');
      view.setUint32(offset, response.mxcsr, true);
      pending = { width, frame, operation, left, right, flags: BigInt(response.flags) };
      return BigInt.asIntN(64, result);
    };
    imports[`${prefix}High`] = (frame, operation, left, right) => {
      assert.ok(pending, 'SSE high lane requires a matching low lane');
      assert.equal(pending.width, width);
      assert.equal(pending.frame, frame);
      assert.equal(pending.operation, operation);
      assert.equal(pending.left, left);
      assert.equal(pending.right, right);
      const flags = pending.flags;
      pending = undefined;
      return flags;
    };
  }
  return imports;
}
