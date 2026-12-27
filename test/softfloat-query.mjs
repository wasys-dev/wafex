// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';

const I64Min = -(1n << 63n);
const I64Max = (1n << 63n) - 1n;
const U64Max = (1n << 64n) - 1n;

function requireNonNegativeOffset(value, name) {
  assert.ok(Number.isSafeInteger(value) && value >= 0, `${name} must be a non-negative safe integer`);
  return BigInt(value);
}

function wasmI64Bits(value, name) {
  assert.equal(typeof value, 'bigint', `${name} must be a Wasm i64 BigInt`);
  assert.ok(value >= I64Min && value <= I64Max, `${name} must fit the signed Wasm i64 input range`);
  return BigInt.asUintN(64, value);
}

function resultU64(value, name) {
  assert.ok(typeof value === 'string' || typeof value === 'bigint', `${name} must be an exact integer string or BigInt`);
  let parsed;
  try {
    parsed = BigInt(value);
  } catch {
    assert.fail(`${name} must contain an exact integer`);
  }
  assert.ok(parsed >= 0n && parsed <= U64Max, `${name} must be an unsigned 64-bit value`);
  return parsed;
}

function hexU64(value) {
  return `0x${value.toString(16).padStart(16, '0')}`;
}

/**
 * Creates the low/high reference imports and scalar x87 integer-conversion import
 * backed by the native FEX SoftFloat query. Each Low import performs one native
 * operation; its matching High import must immediately consume that result.
 */
export function createSoftFloatImports({ query, memory, frameBase, fcwOffset, invalidOffset, x87FlagsBaseOffset }) {
  assert.equal(typeof query, 'function', 'query must be a function');
  assert.ok(memory instanceof WebAssembly.Memory, 'memory must be a WebAssembly.Memory');

  let expectedFrame;
  if (typeof frameBase === 'bigint') {
    expectedFrame = frameBase;
  } else {
    assert.ok(Number.isSafeInteger(frameBase) && frameBase >= 0, 'frameBase must be a non-negative safe integer or BigInt');
    expectedFrame = BigInt(frameBase);
  }
  assert.ok(expectedFrame >= 0n && expectedFrame <= U64Max, 'frameBase must fit in u64');

  const FCWOffset = requireNonNegativeOffset(fcwOffset, 'fcwOffset');
  const InvalidOffset = requireNonNegativeOffset(invalidOffset, 'invalidOffset');
  const X87FlagsBaseOffset = requireNonNegativeOffset(x87FlagsBaseOffset, 'x87FlagsBaseOffset');
  const X87AdditionalStatusBits = [1, 2, 3, 4, 5, 6, 7, 15];
  const X87AdditionalStatusMask = 0x80fe;
  const X87ConditionBits = [8, 9, 10, 14];
  const X87ConditionMask = 0x4700;
  let pending = null;

  function checkFrame(frame) {
    assert.equal(typeof frame, 'bigint', 'Frame must be a Wasm i64 BigInt');
    assert.equal(frame, expectedFrame, 'soft-float import received an unexpected frame pointer');
  }

  function frameView(offset, width, field) {
    // Reacquire memory.buffer for every call because WebAssembly.Memory.grow may replace it.
    const buffer = memory.buffer;
    const byteOffsetBig = expectedFrame + offset;
    assert.ok(byteOffsetBig <= BigInt(Number.MAX_SAFE_INTEGER), `${field} address must be safely representable`);
    const byteOffset = Number(byteOffsetBig);
    assert.ok(byteOffset + width <= buffer.byteLength, `${field} must fit in guest memory`);
    return { view: new DataView(buffer), byteOffset };
  }

  function readFCW(frame) {
    checkFrame(frame);
    const { view, byteOffset } = frameView(FCWOffset, 2, 'x87 FCW');
    return view.getUint16(byteOffset, true);
  }

  function applyStatus(frame, invalid, status, cond, condMask) {
    assert.ok(Number.isInteger(invalid) && (invalid === 0 || invalid === 1),
      'soft-float invalid result must be 0 or 1');
    assert.ok(Number.isInteger(status) && status >= 0 && status <= 0xffff && (status & ~X87AdditionalStatusMask) === 0,
      'soft-float x87_status result must be a valid additional status bitmask');
    if (invalid === 1) {
      checkFrame(frame);
      const { view, byteOffset } = frameView(InvalidOffset, 1, 'x87 invalid flag');
      view.setUint8(byteOffset, 1);
    }
    if (status !== 0) {
      checkFrame(frame);
      for (const bit of X87AdditionalStatusBits) {
        if ((status & (1 << bit)) !== 0) {
          const { view, byteOffset } = frameView(X87FlagsBaseOffset + BigInt(bit), 1, `x87 status bit ${bit}`);
          view.setUint8(byteOffset, 1);
        }
      }
    }
    if (cond !== undefined || condMask !== undefined) {
      assert.ok(Number.isInteger(condMask) && condMask >= 0 && condMask <= 0xffff && (condMask & ~X87ConditionMask) === 0,
        'soft-float x87_cond_mask result must be a valid condition bitmask');
      assert.ok(Number.isInteger(cond) && cond >= 0 && cond <= 0xffff && (cond & ~condMask) === 0,
        'soft-float x87_cond result must be masked by x87_cond_mask');
      if (condMask !== 0) {
        checkFrame(frame);
        for (const bit of X87ConditionBits) {
          if ((condMask & (1 << bit)) !== 0) {
            const { view, byteOffset } = frameView(X87FlagsBaseOffset + BigInt(bit), 1, `x87 condition bit ${bit}`);
            view.setUint8(byteOffset, (cond & (1 << bit)) !== 0 ? 1 : 0);
          }
        }
      }
    }
  }

  function parseOperation(kind, operation) {
    assert.equal(typeof operation, 'number', 'operation must be a Wasm i32 JS number');
    const maxOperation = kind === 'binary' ? 15 : kind === 'convert' ? 3 : kind === 'unary' ? 14 : -1;
    assert.ok(Number.isInteger(operation) && operation >= 0 && operation <= maxOperation,
      `${kind} operation must be in the range 0..${maxOperation}`);
    return operation;
  }

  function parseImportArgs(kind, args, expectedLength) {
    assert.equal(args.length, expectedLength, `${kind} import received an unexpected argument count`);
    const [frame, operation, ...rawValues] = args;
    checkFrame(frame);
    const parsedOperation = parseOperation(kind, operation);
    const values = rawValues.map((value, index) => wasmI64Bits(value, `${kind} operand ${index}`));
    return { frame, operation: parsedOperation, values };
  }

  function callNative(kind, frame, operation, fcw, values) {
    const args = [
      '--softfloat-query',
      kind,
      String(operation),
      String(fcw),
      ...values.map(hexU64),
    ];
    const result = query(args, `x87 soft-float ${kind}`);
    assert.ok(result && typeof result === 'object' && !Array.isArray(result), 'soft-float query must return a JSON object');
    const low = resultU64(result.lo, 'soft-float result lo');
    const high = resultU64(result.hi, 'soft-float result hi');
    applyStatus(frame, result.invalid, result.x87_status, result.x87_cond, result.x87_cond_mask);
    return { low, high };
  }

  function callIntegerNative(frame, width, truncate, fcw, values) {
    const args = [
      '--softfloat-query',
      'integer',
      String(width),
      String(fcw),
      ...values.map(hexU64),
      String(truncate),
    ];
    const result = query(args, 'x87 soft-float integer conversion');
    assert.ok(result && typeof result === 'object' && !Array.isArray(result), 'soft-float integer query must return a JSON object');
    const value = resultU64(result.value, 'soft-float integer result');
    applyStatus(frame, result.invalid, result.x87_status);
    return BigInt.asIntN(64, value);
  }

  function callCompareNative(frame, quiet, fcw, values) {
    const args = [
      '--softfloat-query',
      'compare',
      String(quiet),
      String(fcw),
      ...values.map(hexU64),
    ];
    const result = query(args, 'x87 soft-float compare');
    assert.ok(result && typeof result === 'object' && !Array.isArray(result), 'soft-float compare query must return a JSON object');
    const value = resultU64(result.value, 'soft-float compare result');
    applyStatus(frame, result.invalid, result.x87_status, result.x87_cond, result.x87_cond_mask);
    return BigInt.asIntN(64, value);
  }

  function parseQuiet(quiet) {
    assert.equal(typeof quiet, 'number', 'quiet flag must be a Wasm i32 JS number');
    assert.ok(quiet === 0 || quiet === 1, 'quiet flag must be 0 or 1');
    return quiet;
  }

  function compareScalar(frame, quiet, leftLow, leftHigh, rightLow, rightHigh) {
    checkFrame(frame);
    const parsedQuiet = parseQuiet(quiet);
    const values = [
      wasmI64Bits(leftLow, 'soft-float compare left low lane'),
      wasmI64Bits(leftHigh, 'soft-float compare left high lane'),
      wasmI64Bits(rightLow, 'soft-float compare right low lane'),
      wasmI64Bits(rightHigh, 'soft-float compare right high lane'),
    ];
    const fcw = readFCW(frame);
    return callCompareNative(frame, parsedQuiet, fcw, values);
  }

  function parseIntegerWidth(width) {
    assert.equal(typeof width, 'number', 'integer width must be a Wasm i32 JS number');
    assert.ok(width === 16 || width === 32 || width === 64, 'integer width must be 16, 32, or 64');
    return width;
  }

  function parseTruncate(truncate) {
    assert.equal(typeof truncate, 'number', 'truncate must be a Wasm i32 JS number');
    assert.ok(truncate === 0 || truncate === 1, 'truncate must be 0 or 1');
    return truncate;
  }

  function toInteger(frame, width, truncate, low, high) {
    checkFrame(frame);
    const parsedWidth = parseIntegerWidth(width);
    const parsedTruncate = parseTruncate(truncate);
    const lowBits = wasmI64Bits(low, 'soft-float integer input low lane');
    const highBits = wasmI64Bits(high, 'soft-float integer input high lane');
    const fcw = readFCW(frame);
    return callIntegerNative(frame, parsedWidth, parsedTruncate, fcw, [lowBits, highBits]);
  }

  function beginPair(kind, args, expectedLength) {
    assert.equal(pending, null, 'soft-float Low/High imports must be consumed before the next operation');
    const parsed = parseImportArgs(kind, args, expectedLength);
    const fcw = readFCW(parsed.frame);
    const result = callNative(kind, parsed.frame, parsed.operation, fcw, parsed.values);
    pending = {
      kind,
      frame: parsed.frame,
      operation: parsed.operation,
      values: parsed.values,
      fcw,
      ...result,
    };
    return result.low;
  }

  function endPair(kind, args, expectedLength) {
    const saved = pending;
    pending = null;
    assert.notEqual(saved, null, 'soft-float High import requires a matching Low call');
    const parsed = parseImportArgs(kind, args, expectedLength);
    assert.equal(saved.kind, kind, 'soft-float High import kind must match its Low call');
    assert.equal(saved.frame, parsed.frame, 'soft-float High frame must match its Low call');
    assert.equal(saved.operation, parsed.operation, 'soft-float High operation must match its Low call');
    assert.deepEqual(saved.values, parsed.values, 'soft-float High operands must match its Low call');
    assert.equal(readFCW(parsed.frame), saved.fcw, 'x87 FCW changed between soft-float Low and High calls');
    return saved.high;
  }

  return {
    WafexSoftFloatBinaryLow: (...args) => beginPair('binary', args, 6),
    WafexSoftFloatBinaryHigh: (...args) => endPair('binary', args, 6),
    WafexSoftFloatConvertLow: (...args) => beginPair('convert', args, 4),
    WafexSoftFloatConvertHigh: (...args) => endPair('convert', args, 4),
    WafexSoftFloatUnaryLow: (...args) => beginPair('unary', args, 4),
    WafexSoftFloatUnaryHigh: (...args) => endPair('unary', args, 4),
    WafexSoftFloatToIntegerScalar: toInteger,
    WafexSoftFloatCompareScalar: compareScalar,
  };
}
