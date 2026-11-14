// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';

const I64Min = -(1n << 63n);
const I64Max = (1n << 63n) - 1n;

function requireOffset(value, name) {
  assert.ok(Number.isSafeInteger(value) && value >= 0, `${name} must be a non-negative safe integer`);
  return BigInt(value);
}

function requireI64(value, name) {
  assert.equal(typeof value, 'bigint', `${name} must use the Wasm i64/BigInt ABI`);
  assert.ok(value >= I64Min && value <= I64Max, `${name} must fit the signed Wasm i64 input range`);
  return value;
}

function hexU64(value) {
  return `0x${BigInt.asUintN(64, value).toString(16)}`;
}

/**
 * Creates paired SSE FMA result and status imports backed by a native FEX
 * query. The Bits import performs the operation once; Flags consumes that
 * exact result and returns only the current operation's exception bits.
 */
export function createSSEFMAImports({ query, memory, frameBase, mxcsrOffset }) {
  assert.equal(typeof query, 'function', 'query must be a function');
  assert.ok(memory instanceof WebAssembly.Memory, 'memory must be a WebAssembly.Memory');

  const expectedFrame = typeof frameBase === 'bigint' ? frameBase : BigInt(frameBase);
  assert.ok(expectedFrame >= 0n && expectedFrame <= (1n << 64n) - 1n, 'frameBase must fit in u64');
  const MXCSROffset = requireOffset(mxcsrOffset, 'mxcsrOffset');
  let pending;

  function checkFrame(frame) {
    requireI64(frame, 'guest frame pointer');
    assert.equal(frame, expectedFrame, 'SSE FMA import received an unexpected guest frame');
  }

  function readMXCSR(frame) {
    checkFrame(frame);
    const offsetBig = expectedFrame + MXCSROffset;
    assert.ok(offsetBig <= BigInt(Number.MAX_SAFE_INTEGER), 'MXCSR address must be safely representable');
    const offset = Number(offsetBig);
    const buffer = memory.buffer;
    assert.ok(offset + 4 <= buffer.byteLength, 'MXCSR must fit in guest memory');
    return { offset, view: new DataView(buffer) };
  }

  function makeBitsImport(width) {
    return (frame, operation, left, right, addend) => {
      checkFrame(frame);
      assert.equal(pending, undefined, 'each SSE FMA result must be consumed before the next operation');
      assert.ok(Number.isInteger(operation) && operation >= 0 && operation <= 3, 'SSE FMA operation must be in the range 0..3');
      requireI64(left, 'SSE FMA left operand');
      requireI64(right, 'SSE FMA right operand');
      requireI64(addend, 'SSE FMA addend');

      const { offset, view } = readMXCSR(frame);
      const control = view.getUint32(offset, true);
      const response = query([
        '--sse-fma-query', String(width), String(operation), String(control),
        hexU64(left), hexU64(right), hexU64(addend),
      ], 'SSE FMA');
      assert.ok(response && typeof response === 'object' && !Array.isArray(response), 'SSE FMA query must return a JSON object');
      assert.equal(typeof response.result, 'string', 'SSE FMA result must be a hexadecimal string');

      let result;
      try {
        result = BigInt(response.result);
      } catch {
        assert.fail('SSE FMA result must contain an exact integer');
      }
      assert.ok(result >= 0n && result < (1n << BigInt(width)), `SSE FMA result must fit in ${width} bits`);
      assert.ok(Number.isInteger(response.flags) && response.flags >= 0 && response.flags <= 63,
        'SSE FMA flags must be a six-bit value');
      assert.ok(Number.isInteger(response.mxcsr) && response.mxcsr >= 0 && response.mxcsr <= 0xffff_ffff,
        'SSE FMA MXCSR must be a u32');
      assert.equal(response.mxcsr, control | response.flags, 'SSE FMA query must preserve sticky MXCSR flags');

      view.setUint32(offset, response.mxcsr, true);
      pending = { width, frame, operation, left, right, addend, flags: BigInt(response.flags) };
      return BigInt.asIntN(64, result);
    };
  }

  function makeFlagsImport(width) {
    return (frame, operation, left, right, addend) => {
      const saved = pending;
      pending = undefined;
      assert.ok(saved, 'SSE FMA Flags import requires a matching Bits call');
      assert.equal(saved.width, width, 'SSE FMA Flags width must match its Bits call');
      assert.equal(saved.frame, frame, 'SSE FMA Flags frame must match its Bits call');
      assert.equal(saved.operation, operation, 'SSE FMA Flags operation must match its Bits call');
      assert.equal(saved.left, left, 'SSE FMA Flags left operand must match its Bits call');
      assert.equal(saved.right, right, 'SSE FMA Flags right operand must match its Bits call');
      assert.equal(saved.addend, addend, 'SSE FMA Flags addend must match its Bits call');
      return saved.flags;
    };
  }

  return {
    FEXWasmSSEFMA32Bits: makeBitsImport(32),
    FEXWasmSSEFMA32Flags: makeFlagsImport(32),
    FEXWasmSSEFMA64Bits: makeBitsImport(64),
    FEXWasmSSEFMA64Flags: makeFlagsImport(64),
  };
}
