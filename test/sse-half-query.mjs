// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';

export function createSSEHalfImports({ query, memory, frameBase, mxcsrOffset }) {
  assert.ok(Number.isSafeInteger(frameBase) && frameBase >= 0);
  assert.ok(Number.isSafeInteger(mxcsrOffset) && mxcsrOffset >= 0);
  const expectedFrame = BigInt(frameBase);
  let pending;

  return {
    FEXWasmSSEHalfConvertBits(frame, direction, rounding, input) {
      assert.equal(frame, expectedFrame);
      assert.equal(pending, undefined, 'each half conversion result must be consumed once');
      assert.ok(direction === 0 || direction === 1);
      assert.ok(Number.isInteger(rounding) && rounding >= 0 && rounding <= 3);
      assert.equal(typeof input, 'bigint');
      const offset = frameBase + mxcsrOffset;
      const view = new DataView(memory.buffer);
      assert.ok(offset + 4 <= view.byteLength);
      const control = view.getUint32(offset, true);
      const response = query([
        '--sse-half-query', String(direction), String(rounding), String(control),
        `0x${BigInt.asUintN(64, input).toString(16)}`,
      ], 'SSE half conversion');
      assert.equal(typeof response.result, 'string');
      const result = BigInt(response.result);
      assert.ok(result >= 0n && result < (1n << (direction === 0 ? 32n : 16n)));
      assert.ok(Number.isInteger(response.flags) && response.flags >= 0 && response.flags <= 63);
      assert.equal(response.mxcsr, control | response.flags, 'SSE helper must preserve existing control and sticky flags');
      view.setUint32(offset, response.mxcsr, true);
      pending = { frame, direction, rounding, input, flags: BigInt(response.flags) };
      return result;
    },
    FEXWasmSSEHalfConvertFlags(frame, direction, rounding, input) {
      assert.ok(pending, 'SSE half flags require a matching result');
      assert.equal(pending.frame, frame);
      assert.equal(pending.direction, direction);
      assert.equal(pending.rounding, rounding);
      assert.equal(pending.input, input);
      const flags = pending.flags;
      pending = undefined;
      return flags;
    },
  };
}
