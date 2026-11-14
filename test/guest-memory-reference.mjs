// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';

const U64Limit = 1n << 64n;
const I64Min = -(1n << 63n);
const I64Max = (1n << 63n) - 1n;
const AtomicOperation = Object.freeze({
  CompareExchange: 0,
  Swap: 1,
  Add: 2,
  Subtract: 3,
  And: 4,
  Clear: 5,
  Or: 6,
  Xor: 7,
  Negate: 8,
});

function requireOffset(value, name) {
  assert.ok(Number.isSafeInteger(value) && value >= 0, `${name} must be a non-negative safe integer`);
  return BigInt(value);
}

function asI64Bits(value, name) {
  assert.equal(typeof value, 'bigint', `${name} must use the Wasm i64/BigInt ABI`);
  assert.ok(value >= I64Min && value <= I64Max, `${name} must fit the signed Wasm i64 input range`);
  return BigInt.asUintN(64, value);
}

function asWasmI64(value) {
  return BigInt.asIntN(64, value);
}

function parseWidth(width, vector = false) {
  assert.equal(typeof width, 'number', 'memory width must use the Wasm i32/Number ABI');
  const widths = vector ? [1, 2, 4, 8, 16] : [1, 2, 4, 8];
  assert.ok(widths.includes(width), `memory width must be one of ${widths.join(', ')}`);
  return width;
}

function parseAtomicOperation(operation) {
  assert.equal(typeof operation, 'number', 'atomic operation must use the Wasm i32/Number ABI');
  assert.ok(Number.isInteger(operation) && operation >= AtomicOperation.CompareExchange && operation <= AtomicOperation.Negate,
    'atomic operation must be in the range 0..8');
  return operation;
}

function parseCodeValidationLength(length) {
  assert.equal(typeof length, 'number', 'code validation length must use the Wasm i32/Number ABI');
  assert.ok(Number.isInteger(length) && length >= 1 && length <= 16, 'code validation length must be in the range 1..16');
  return length;
}

function readLittleEndian(view, offset, width) {
  let value = 0n;
  for (let index = 0; index < width; ++index) {
    value |= BigInt(view.getUint8(offset + index)) << BigInt(index * 8);
  }
  return value;
}

function writeLittleEndian(view, offset, value, width) {
  for (let index = 0; index < width; ++index) {
    view.setUint8(offset + index, Number((value >> BigInt(index * 8)) & 0xffn));
  }
}

function lowMask(width) {
  return width === 8 ? U64Limit - 1n : (1n << BigInt(width * 8)) - 1n;
}

function laneBytes(low, high) {
  const result = new Uint8Array(16);
  const view = new DataView(result.buffer);
  view.setBigUint64(0, low, true);
  view.setBigUint64(8, high, true);
  return result;
}

function samePair(saved, values, label) {
  assert.ok(saved, `${label} high import requires a matching low call`);
  assert.deepEqual(saved.arguments, values, `${label} high import arguments must match its low call`);
}

/**
 * Build sequential reference imports for the native FEX WasmIRProbe.
 * These model bounds faults and memory values; they do not model cross-thread
 * coordination or prove the production helper's synchronization behavior.
 */
export function createGuestMemoryImports({ memory, frameBase, synchronousFaultOffset, memoryFaultAddressOffset }) {
  assert.ok(memory instanceof WebAssembly.Memory, 'memory must be a WebAssembly.Memory');
  const expectedFrame = typeof frameBase === 'bigint' ? frameBase : BigInt(frameBase);
  assert.ok(expectedFrame >= 0n && expectedFrame < U64Limit, 'frameBase must fit in u64');
  const faultOffset = requireOffset(synchronousFaultOffset, 'synchronousFaultOffset');
  const addressOffset = requireOffset(memoryFaultAddressOffset, 'memoryFaultAddressOffset');
  let pendingVectorLoad;
  let pendingCAS128;

  function checkFrame(frame) {
    const frameBits = asI64Bits(frame, 'guest frame pointer');
    assert.equal(frameBits, expectedFrame, 'guest-memory import received an unexpected frame pointer');
  }

  function frameField(offset, width, name) {
    const byteOffsetBig = expectedFrame + offset;
    assert.ok(byteOffsetBig <= BigInt(Number.MAX_SAFE_INTEGER), `${name} offset must be safely representable`);
    const byteOffset = Number(byteOffsetBig);
    const buffer = memory.buffer;
    assert.ok(byteOffset + width <= buffer.byteLength, `${name} must fit in guest memory`);
    return { view: new DataView(buffer), byteOffset };
  }

  function clearFault() {
    const { view, byteOffset } = frameField(faultOffset, 8, 'synchronous fault record');
    view.setBigUint64(byteOffset, 0n, true);
    const { view: addressView, byteOffset: addressByteOffset } = frameField(addressOffset, 8, 'memory fault address');
    addressView.setBigUint64(addressByteOffset, 0n, true);
  }

  function recordPageFault(address, isWrite) {
    const errorCode = isWrite ? 6n : 4n;
    const record = 1n | (11n << 8n) | (14n << 16n) | (1n << 24n) | (errorCode << 32n);
    const { view, byteOffset } = frameField(faultOffset, 8, 'synchronous fault record');
    view.setBigUint64(byteOffset, record, true);
    const { view: addressView, byteOffset: addressByteOffset } = frameField(addressOffset, 8, 'memory fault address');
    addressView.setBigUint64(addressByteOffset, address, true);
  }

  function recordInstructionFetchFault(address) {
    const errorCode = 4n | 16n; // user read plus instruction fetch
    const record = 1n | (11n << 8n) | (14n << 16n) | (1n << 24n) | (errorCode << 32n);
    const { view, byteOffset } = frameField(faultOffset, 8, 'synchronous fault record');
    view.setBigUint64(byteOffset, record, true);
    const { view: addressView, byteOffset: addressByteOffset } = frameField(addressOffset, 8, 'memory fault address');
    addressView.setBigUint64(addressByteOffset, address, true);
  }

  function recordGeneralProtectionFault() {
    const record = 1n | (11n << 8n) | (13n << 16n) | (128n << 24n);
    const { view, byteOffset } = frameField(faultOffset, 8, 'synchronous fault record');
    view.setBigUint64(byteOffset, record, true);
    const { view: addressView, byteOffset: addressByteOffset } = frameField(addressOffset, 8, 'memory fault address');
    addressView.setBigUint64(addressByteOffset, 0n, true);
  }

  function validateRange(address, width, isWrite) {
    const endExclusive = address + BigInt(width);
    if (address === 0n || endExclusive > U64Limit || endExclusive > BigInt(memory.buffer.byteLength)) {
      recordPageFault(address, isWrite);
      return null;
    }
    return Number(address);
  }

  function validateInstructionRange(address, width) {
    const endExclusive = address + BigInt(width);
    const memoryLength = BigInt(memory.buffer.byteLength);
    if (address === 0n || endExclusive > U64Limit || endExclusive > memoryLength) {
      const faultAddress = address !== 0n && address < memoryLength && endExclusive > memoryLength ? memoryLength : address;
      recordInstructionFetchFault(faultAddress);
      return null;
    }
    return Number(address);
  }

  function validateCodeBytes(frame, addressArgument, expectedLowArgument, expectedHighArgument, lengthArgument) {
    checkFrame(frame);
    const length = parseCodeValidationLength(lengthArgument);
    const address = asI64Bits(addressArgument, 'code validation address');
    const expectedLow = asI64Bits(expectedLowArgument, 'code validation expected low bytes');
    const expectedHigh = asI64Bits(expectedHighArgument, 'code validation expected high bytes');
    clearFault();

    const offset = validateInstructionRange(address, length);
    if (offset === null) return 0n;

    const view = new DataView(memory.buffer);
    for (let index = 0; index < length; ++index) {
      const expected = index < 8 ? expectedLow : expectedHigh;
      const shift = BigInt((index & 7) * 8);
      if (view.getUint8(offset + index) !== Number((expected >> shift) & 0xffn)) return 1n;
    }
    return 0n;
  }

  function loadScalar(addressArgument, frame, widthArgument) {
    checkFrame(frame);
    const width = parseWidth(widthArgument);
    clearFault();
    const address = asI64Bits(addressArgument, 'guest address');
    const offset = validateRange(address, width, false);
    if (offset === null) return 0n;
    return asWasmI64(readLittleEndian(new DataView(memory.buffer), offset, width));
  }

  function storeScalar(addressArgument, valueArgument, frame, widthArgument) {
    checkFrame(frame);
    const width = parseWidth(widthArgument);
    const value = asI64Bits(valueArgument, 'guest store value');
    clearFault();
    const address = asI64Bits(addressArgument, 'guest address');
    const offset = validateRange(address, width, true);
    if (offset === null) return;
    writeLittleEndian(new DataView(memory.buffer), offset, value, width);
  }

  function atomic(addressArgument, valueArgument, expectedArgument, frame, widthArgument, operationArgument) {
    checkFrame(frame);
    const width = parseWidth(widthArgument);
    const operation = parseAtomicOperation(operationArgument);
    const value = asI64Bits(valueArgument, 'atomic value');
    const expected = asI64Bits(expectedArgument, 'atomic expected value');
    clearFault();
    const address = asI64Bits(addressArgument, 'guest address');
    const offset = validateRange(address, width, true);
    if (offset === null) return 0n;

    const view = new DataView(memory.buffer);
    const mask = lowMask(width);
    const old = readLittleEndian(view, offset, width);
    let replacement = old;
    switch (operation) {
    case AtomicOperation.CompareExchange:
      if (old === (expected & mask)) replacement = value & mask;
      break;
    case AtomicOperation.Swap: replacement = value & mask; break;
    case AtomicOperation.Add: replacement = (old + value) & mask; break;
    case AtomicOperation.Subtract: replacement = (old - value) & mask; break;
    case AtomicOperation.And: replacement = old & value; break;
    case AtomicOperation.Clear: replacement = old & ~value & mask; break;
    case AtomicOperation.Or: replacement = old | value; break;
    case AtomicOperation.Xor: replacement = old ^ value; break;
    case AtomicOperation.Negate: replacement = (0n - old) & mask; break;
    default: assert.fail('validated atomic operation was not handled');
    }
    if (operation !== AtomicOperation.CompareExchange || old === (expected & mask)) {
      writeLittleEndian(view, offset, replacement, width);
    }
    return asWasmI64(old);
  }

  function loadVectorLow(addressArgument, frame, widthArgument) {
    checkFrame(frame);
    const width = parseWidth(widthArgument, true);
    clearFault();
    const address = asI64Bits(addressArgument, 'guest vector address');
    const offset = validateRange(address, width, false);
    let low = 0n;
    let high = 0n;
    if (offset !== null) {
      const view = new DataView(memory.buffer);
      low = readLittleEndian(view, offset, Math.min(width, 8));
      if (width > 8) high = readLittleEndian(view, offset + 8, width - 8);
    }
    const arguments_ = [address, asI64Bits(frame, 'guest frame pointer'), width];
    pendingVectorLoad = { arguments: arguments_, low, high };
    return asWasmI64(low);
  }

  function loadVectorHigh(addressArgument, frame, widthArgument) {
    const arguments_ = [asI64Bits(addressArgument, 'guest vector address'), asI64Bits(frame, 'guest frame pointer'),
      parseWidth(widthArgument, true)];
    const saved = pendingVectorLoad;
    pendingVectorLoad = undefined;
    samePair(saved, arguments_, 'vector load');
    return asWasmI64(saved.high);
  }

  function storeVector(addressArgument, lowArgument, highArgument, frame, widthArgument) {
    checkFrame(frame);
    const width = parseWidth(widthArgument, true);
    const low = asI64Bits(lowArgument, 'guest vector low lane');
    const high = asI64Bits(highArgument, 'guest vector high lane');
    clearFault();
    const address = asI64Bits(addressArgument, 'guest vector address');
    const offset = validateRange(address, width, true);
    if (offset === null) return;
    const lanes = laneBytes(low, high);
    const view = new DataView(memory.buffer);
    for (let index = 0; index < width; ++index) view.setUint8(offset + index, lanes[index]);
  }

  function cas128Low(addressArgument, expectedLowArgument, expectedHighArgument, desiredLowArgument, desiredHighArgument, frame) {
    checkFrame(frame);
    const address = asI64Bits(addressArgument, 'CAS128 address');
    const expectedLow = asI64Bits(expectedLowArgument, 'CAS128 expected low lane');
    const expectedHigh = asI64Bits(expectedHighArgument, 'CAS128 expected high lane');
    const desiredLow = asI64Bits(desiredLowArgument, 'CAS128 desired low lane');
    const desiredHigh = asI64Bits(desiredHighArgument, 'CAS128 desired high lane');
    clearFault();
    if ((address & 0xfn) !== 0n) {
      recordGeneralProtectionFault();
      pendingCAS128 = { arguments: [address, expectedLow, expectedHigh, desiredLow, desiredHigh, asI64Bits(frame, 'guest frame pointer')], low: 0n, high: 0n };
      return 0n;
    }
    const offset = validateRange(address, 16, true);
    let low = 0n;
    let high = 0n;
    if (offset !== null) {
      const view = new DataView(memory.buffer);
      low = readLittleEndian(view, offset, 8);
      high = readLittleEndian(view, offset + 8, 8);
      if (low === expectedLow && high === expectedHigh) {
        const desired = laneBytes(desiredLow, desiredHigh);
        for (let index = 0; index < 16; ++index) view.setUint8(offset + index, desired[index]);
      }
    }
    pendingCAS128 = {
      arguments: [address, expectedLow, expectedHigh, desiredLow, desiredHigh, asI64Bits(frame, 'guest frame pointer')],
      low,
      high,
    };
    return asWasmI64(low);
  }

  function cas128High(addressArgument, expectedLowArgument, expectedHighArgument, desiredLowArgument, desiredHighArgument, frame) {
    const arguments_ = [asI64Bits(addressArgument, 'CAS128 address'), asI64Bits(expectedLowArgument, 'CAS128 expected low lane'),
      asI64Bits(expectedHighArgument, 'CAS128 expected high lane'), asI64Bits(desiredLowArgument, 'CAS128 desired low lane'),
      asI64Bits(desiredHighArgument, 'CAS128 desired high lane'), asI64Bits(frame, 'guest frame pointer')];
    const saved = pendingCAS128;
    pendingCAS128 = undefined;
    samePair(saved, arguments_, 'CAS128');
    return asWasmI64(saved.high);
  }

  return {
    FEXWasmValidateCodeBytes: validateCodeBytes,
    FEXWasmMemoryLoad: loadScalar,
    FEXWasmMemoryStore: storeScalar,
    FEXWasmMemoryAtomic: atomic,
    FEXWasmMemoryLoadVectorLow: loadVectorLow,
    FEXWasmMemoryLoadVectorHigh: loadVectorHigh,
    FEXWasmMemoryStoreVectorScalar: storeVector,
    FEXWasmMemoryCAS128Low: cas128Low,
    FEXWasmMemoryCAS128High: cas128High,
  };
}
