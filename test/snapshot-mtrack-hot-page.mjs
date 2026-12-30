// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {instantiateMemoryBlock} from '../runtime/snapshot-block.mjs';

const FRAME = 0x40000n;
const OFF_RIP = 24;
const OFF_GPR = 32;
const OFF_XMM = 448;
const OFF_NZCV = 1032;
const OFF_FAULT = 1808;
const OFF_PCACHE = 3256;
const OFF_EPOCH = 3264;
const OFF_BUDGET = 4112;
const PAGE_CACHE_BASE = 0x100000;
const PAGE_CACHE_MASK = 524256;
const ENTRY_GUEST_PAGE = 128;
const ENTRY_PERMS = 144;
const ENTRY_HOST_DELTA = 152;
const DATA_BASE = Number(FRAME) + 0x2000;
const GUEST_PAGE0 = 0x400000n;
const GUEST_PAGE1 = GUEST_PAGE0 + 0x1000n;
const WIRE_RETRY_ONCE = 0;
const WIRE_TRANSIENT = 1;
const WIRE_REJECT = 2;
const ACCESS_KIND = {scalar: 1, vector: 2, atomic: 3, memop: 4};
const PAGE_FLAG_CODE_GUARD = 1;

function uleb(n) {
  const out = [];
  do {
    let b = n & 0x7f;
    n >>>= 7;
    if (n) b |= 0x80;
    out.push(b);
  } while (n);
  return out;
}

function sleb(n) {
  const out = [];
  while (true) {
    const b = n & 0x7f;
    n >>= 7;
    if ((n === 0 && (b & 0x40) === 0) || (n === -1 && (b & 0x40) !== 0)) {
      out.push(b);
      return out;
    }
    out.push(b | 0x80);
  }
}

function readUleb(buf, pos) {
  let value = 0;
  let shift = 0;
  while (true) {
    const byte = buf[pos++];
    value |= (byte & 0x7f) << shift;
    if (!(byte & 0x80)) return [value, pos];
    shift += 7;
  }
}

function setPageEntry(view, page, hostBase, perms) {
  const slot = PAGE_CACHE_BASE + Number(((page >> 7n) ^ (page >> 21n)) & BigInt(PAGE_CACHE_MASK));
  view.setBigUint64(slot + ENTRY_GUEST_PAGE, page, true);
  view.setBigUint64(slot + ENTRY_PERMS, (1n << 32n) | BigInt(perms), true);
  view.setBigInt64(slot + ENTRY_HOST_DELTA, BigInt(hostBase) - page, true);
}

function buildVectorBridge(memory, loadSpan, storeSpan) {
  const section = (id, body) => [id, ...uleb(body.length), ...body];
  const name = (value) => [...uleb(value.length), ...Buffer.from(value)];
  const scratch = Number(FRAME) + 4208;
  const types = section(1, [
    4,
    0x60, 3, 0x7e, 0x7e, 0x7f, 0,
    0x60, 3, 0x7e, 0x7e, 0x7f, 0,
    0x60, 3, 0x7e, 0x7e, 0x7f, 1, 0x7b,
    0x60, 4, 0x7e, 0x7b, 0x7e, 0x7f, 0,
  ]);
  const imports = section(2, [
    3,
    ...name('env'), ...name('memory'), 2, 0x07, ...uleb(128), ...uleb(128),
    ...name('env'), ...name('js_load'), 0, 0,
    ...name('env'), ...name('js_store'), 0, 1,
  ]);
  const functions = section(3, [2, 2, 3]);
  const exports = section(7, [
    2,
    ...name('load_vec'), 0, 2,
    ...name('store_vec'), 0, 3,
  ]);
  const loadBody = [
    0, 0x20, 0, 0x20, 1, 0x20, 2, 0x10, 0,
    0x42, ...sleb(scratch), 0xfd, 0x00, 0x00, 0x00, 0x0b,
  ];
  const storeBody = [
    0, 0x42, ...sleb(scratch), 0x20, 1, 0xfd, 0x0b, 0x00, 0x00,
    0x20, 0, 0x20, 2, 0x20, 3, 0x10, 1, 0x0b,
  ];
  const code = section(10, [
    2, ...uleb(loadBody.length), ...loadBody,
    ...uleb(storeBody.length), ...storeBody,
  ]);
  const wasm = new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...types, ...imports, ...functions, ...exports, ...code,
  ]);
  return new WebAssembly.Instance(new WebAssembly.Module(wasm), {
    env: {
      memory,
      js_load(address, _state, width) {
        const out = new Uint8Array(memory.buffer, scratch, 16);
        out.fill(0);
        const input = loadSpan(address, Number(width));
        out.set(input.subarray(0, 16));
      },
      js_store(address, _state, width) {
        const input = new Uint8Array(memory.buffer, scratch, Math.min(Number(width), 16)).slice();
        storeSpan(address, input);
      },
    },
  }).exports;
}

function compile(compilerModule, bytes, enabled) {
  const compiler = createSnapshotCompiler(compilerModule, {
    dispatch: true,
    memoryProvider: 'external',
    profile: 'general',
    sharedMemory: true,
    hoistFastMem: true,
    inlineTlb: true,
    externalMMMTrackCodegen: enabled,
  });
  try {
    return compiler.compile(0x401000n, Buffer.from(bytes, 'hex'), 1, 128).block;
  } finally {
    compiler.close();
  }
}

function compileModeBlock(compilerModule, bytes, mode, limit, address) {
  return compileModeResult(compilerModule, bytes, mode, limit, address).block;
}

function compileModeResult(compilerModule, bytes, mode, limit, address) {
  const stage2 = mode === 'stage2';
  const traceStage2Xadd8 = stage2 && typeof bytes === 'string' &&
    bytes.toLowerCase() === 'f00fc00fffc0';
  const traceStage2AddGuardExit = stage2 && typeof bytes === 'string' &&
    bytes.toLowerCase() === '0501000000488907ba01000000';
  const traceStage2SbbCf0 = stage2 && typeof bytes === 'string' &&
    bytes.toLowerCase() === 'f91d00000000488907ba01000000';
  const traceStage2MarkerOnly = stage2 && typeof bytes === 'string' &&
    bytes.toLowerCase() === 'ba01000000';
  const compiler = createSnapshotCompiler(compilerModule, {
    dispatch: true,
    memoryProvider: 'external',
    profile: 'general',
    sharedMemory: true,
    hoistFastMem: true,
    inlineTlb: true,
    externalMMMTrackCodegen: mode !== 'off',
    externalMMMTrackStage2: stage2,
    multiblock: stage2,
    collectOperations: traceStage2Xadd8 || traceStage2AddGuardExit || traceStage2SbbCf0 || traceStage2MarkerOnly,
    collectOperationSequence: traceStage2AddGuardExit || traceStage2SbbCf0 || traceStage2MarkerOnly,
  });
  try {
    const result = compiler.compile(address, Buffer.from(bytes, 'hex'), limit, 128);
    if (traceStage2Xadd8) {
      console.log(`WAFEX_STAGE2_XADD8_POSTRA_OPS=${result.telemetry.operations.join(',')}`);
    }
    if (traceStage2AddGuardExit) {
      console.log(`WAFEX_STAGE2_ADD_GUARD_EXIT_POSTRA_OPS=${result.telemetry.operationSequence.join(',')} markers=${result.telemetry.markers.join(',')} marker-ops=${result.telemetry.markerOperationPositions.join(',')}`);
    }
    if (traceStage2SbbCf0) {
      console.log(`WAFEX_STAGE2_SBB_CF0_POSTRA_OPS=${result.telemetry.operationSequence.join(',')} markers=${result.telemetry.markers.join(',')} marker-ops=${result.telemetry.markerOperationPositions.join(',')}`);
    }
    if (traceStage2MarkerOnly) {
      console.log(`WAFEX_STAGE2_MARKER_ONLY_POSTRA_OPS=${result.telemetry.operationSequence.join(',')} markers=${result.telemetry.markers.join(',')} marker-ops=${result.telemetry.markerOperationPositions.join(',')}`);
    }
    return result;
  } finally {
    compiler.close();
  }
}

function toBytes(value, width) {
  let remaining = BigInt(value);
  const bytes = new Uint8Array(width);
  for (let i = 0; i < width; ++i) {
    bytes[i] = Number(remaining & 0xffn);
    remaining >>= 8n;
  }
  return bytes;
}

function runHotPageCase(compilerModule, testCase) {
  const memory = new WebAssembly.Memory({
    address: 'i64', shared: true, initial: 128n, maximum: 128n,
  });
  const view = new DataView(memory.buffer);
  const blockBytes = compile(compilerModule, testCase.bytes, true);
  assert(WebAssembly.validate(blockBytes), `${testCase.name}: generated module must validate`);
  const compiled = new WebAssembly.Module(blockBytes);
  const imports = WebAssembly.Module.imports(compiled).filter(({kind}) => kind === 'function');
  const hasStoreHelper = {
    scalar: (name) => name === 'WafexMemoryStore' || /^WafexFastMemStore/.test(name),
    vector: (name) => name === 'WafexMemoryStoreVector' || /^WafexFastMemStore/.test(name),
    atomic: (name) => name === 'WafexMemoryAtomic',
    memop: (name) => /^WafexMemoryBulk(Set|Copy)$/.test(name) ||
      name === 'WafexMemoryStore' || /^WafexFastMemStore/.test(name),
  }[testCase.access];
  assert(typeof hasStoreHelper === 'function' && imports.some(({name}) => hasStoreHelper(name)),
    `${testCase.name}: MTrack store must retain its access-class memory helper path`);

  const stats = {begin: 0, commit: 0, reject: 0, kinds: [], beginLengths: [], tokens: 0};
  let guardActive = false;
  let pageFlags = 0;
  let guardMode = 'reject';
  let guardBaseline = null;
  const hostOffset = (address, width) => {
    const relative = BigInt(address) - GUEST_PAGE0;
    assert(relative >= 0n && relative + BigInt(width) <= 0x2000n,
      `${testCase.name}: guest span must have mapped backing`);
    return DATA_BASE + Number(relative);
  };
  const guestSpan = (address, width) =>
    new Uint8Array(memory.buffer, hostOffset(address, width), width);
  const readSpan = (address, width) => guestSpan(address, width).slice();
  const frameNumber = (state) => Number(state ?? FRAME);
  const markFault = (state) => view.setUint8(frameNumber(state) + OFF_FAULT, 1);

  function kwfex_code_write_begin_v1(
      cpu, asid, address, pfn, mappingGen, contentGen, storeLen, accessKind) {
    assert.equal(cpu, FRAME, `${testCase.name}: barrier must receive the active frame`);
    assert.equal(pageFlags & PAGE_FLAG_CODE_GUARD, PAGE_FLAG_CODE_GUARD,
      `${testCase.name}: write barrier requires CODE_GUARD descriptor state`);
    assert.equal(asid, 1n);
    assert.equal(pfn, 0x55n);
    assert.equal(mappingGen, 1n);
    assert.equal(contentGen, 1n);
    assert(storeLen > 0);
    stats.begin++;
    stats.kinds.push(accessKind);
    stats.beginLengths.push(storeLen);
    const offset = hostOffset(address, storeLen) - DATA_BASE;
    if (guardBaseline) {
      assert.deepEqual(
        Array.from(guestSpan(address, storeLen)),
        Array.from(guardBaseline.subarray(offset, offset + storeLen)),
        `${testCase.name}: write bytes changed before begin_v1`,
      );
    }
    if (guardMode === 'reject') {
      stats.reject++;
      markFault(FRAME);
      return {result: WIRE_REJECT, token: 0n};
    }
    if (guardMode === 'transient') {
      stats.transient = (stats.transient ?? 0) + 1;
      pageFlags = 0;
      setPageEntry(view, GUEST_PAGE0, DATA_BASE, 3);
      if (testCase.crossPage) {
        setPageEntry(view, GUEST_PAGE1, DATA_BASE + 0x1000, 3);
      }
      guardActive = false;
      return {result: WIRE_TRANSIENT, token: 0n};
    }
    return {result: WIRE_RETRY_ONCE, token: BigInt(++stats.tokens)};
  }

  function kwfex_code_write_commit_v1(
      _cpu, token, asid, address, pfn, mappingGen, writtenLen, accessKind) {
    assert(token > 0n, `${testCase.name}: commit must carry the begin token`);
    assert.equal(asid, 1n);
    assert(address >= GUEST_PAGE0 && address < GUEST_PAGE0 + 0x2000n);
    assert.equal(pfn, 0x55n);
    assert.equal(mappingGen, 1n);
    assert.equal(accessKind, stats.kinds.at(-1));
    assert.equal(stats.tokens, Number(token));
    if (writtenLen === 0) {
      stats.cancelled = (stats.cancelled ?? 0) + 1;
      return WIRE_RETRY_ONCE;
    }
    assert(writtenLen > 0);
    stats.commit++;
    return WIRE_RETRY_ONCE;
  }

  function preflightGuest(address, width, state) {
    if (!guardActive) return true;
    const begin = kwfex_code_write_begin_v1(
      FRAME, 1n, BigInt(address), 0x55n, 1n, 1n, width,
      ACCESS_KIND.memop);
    if (begin.result === WIRE_REJECT) {
      markFault(state);
      return false;
    }
    if (begin.result === WIRE_TRANSIENT) return true;
    assert.equal(begin.result, WIRE_RETRY_ONCE,
      `${testCase.name}: bulk preflight accepts only retry or reject`);
    kwfex_code_write_commit_v1(
      FRAME, begin.token, 1n, BigInt(address), 0x55n, 1n, 0,
      ACCESS_KIND.memop);
    markFault(state);
    return false;
  }

  function writeGuest(address, payload, accessKind, state) {
    const target = guestSpan(address, payload.length);
    if (!guardActive) {
      target.set(payload);
      return true;
    }
    const begin = kwfex_code_write_begin_v1(
      FRAME, 1n, BigInt(address), 0x55n, 1n, 1n, payload.length,
      ACCESS_KIND[accessKind]);
    if (begin.result === WIRE_REJECT) {
      markFault(state);
      return false;
    }
    if (begin.result === WIRE_TRANSIENT) {
      target.set(payload);
      return true;
    }
    assert.equal(begin.result, WIRE_RETRY_ONCE,
      `${testCase.name}: only RETRY_ONCE, TRANSIENT, or REJECT is valid`);
    target.set(payload);
    assert.equal(
      kwfex_code_write_commit_v1(
        FRAME, begin.token, 1n, BigInt(address), 0x55n, 1n, payload.length,
        ACCESS_KIND[accessKind]),
      WIRE_RETRY_ONCE,
    );
    return true;
  }

  const vector = buildVectorBridge(memory, readSpan, (address, payload) => {
    if (!writeGuest(address, payload, 'vector', FRAME)) markFault(FRAME);
  });
  const runtime = {
    WafexMemoryLoad(address, _state, width) {
      const bytes = readSpan(address, Number(width));
      let result = 0n;
      for (let i = bytes.length - 1; i >= 0; --i) result = (result << 8n) | BigInt(bytes[i]);
      return result;
    },
    WafexMemoryStore(address, value, state, width) {
      const byteWidth = Number(width);
      if (byteWidth > 8) {
        if (!preflightGuest(address, byteWidth, state)) markFault(state);
        return;
      }
      if (!writeGuest(address, toBytes(value, byteWidth), 'scalar', state)) markFault(state);
    },
    WafexMemoryLoadVector: vector.load_vec,
    WafexMemoryStoreVector: vector.store_vec,
    WafexMemoryAtomic(address, value, _expected, state, width) {
      const old = readSpan(address, Number(width));
      let result = 0n;
      for (let i = old.length - 1; i >= 0; --i) result = (result << 8n) | BigInt(old[i]);
      if (!writeGuest(address, toBytes(value, Number(width)), 'atomic', state)) markFault(state);
      return result;
    },
    WafexMemoryBulkSet(address, value, count, elementWidth, state) {
      const length = Number(count) * Number(elementWidth);
      const unit = toBytes(value, Number(elementWidth));
      const payload = new Uint8Array(length);
      for (let i = 0; i < length; i += unit.length) payload.set(unit, i);
      return writeGuest(address, payload, 'memop', state) ? 0n : BigInt(count);
    },
    WafexMemoryBulkCopy(address, source, count, elementWidth, state) {
      const length = Number(count) * Number(elementWidth);
      const payload = readSpan(source, length);
      return writeGuest(address, payload, 'memop', state) ? 0n : BigInt(count);
    },
  };
  for (const {name, kind} of imports) {
    if (kind === 'function' && !Object.hasOwn(runtime, name)) runtime[name] = () => 0n;
  }
  const instance = instantiateMemoryBlock(compiled, memory, runtime, {
    general: true, hoistFastMem: true,
  });

  const initPageEntries = (guarded) => {
    pageFlags = guarded ? PAGE_FLAG_CODE_GUARD : 0;
    setPageEntry(view, GUEST_PAGE0, DATA_BASE, guarded ? 1 : 3);
    setPageEntry(view, GUEST_PAGE1, DATA_BASE + 0x1000, 3);
    if (testCase.crossPage) {
      setPageEntry(view, GUEST_PAGE1, DATA_BASE + 0x1000, guarded ? 1 : 3);
    }
  };
  const setFrame = (phase) => {
    view.setBigUint64(Number(FRAME) + OFF_RIP, 0x401000n, true);
    view.setBigUint64(Number(FRAME) + OFF_PCACHE, BigInt(PAGE_CACHE_BASE), true);
    view.setBigUint64(Number(FRAME) + OFF_EPOCH, (1n << 32n) | 1n, true);
    view.setUint32(Number(FRAME) + OFF_BUDGET, 1, true);
    view.setUint8(Number(FRAME) + OFF_FAULT, 0);
    for (let index = 0; index < 8; ++index)
      view.setBigUint64(Number(FRAME) + OFF_GPR + index * 8, 0n, true);
    view.setBigUint64(Number(FRAME) + OFF_GPR + 7 * 8, testCase.address, true);
    return testCase.setInputs(view, phase);
  };

  initPageEntries(false);
  const warmPayload = setFrame('warm');
  if (testCase.skipWarmPayloadCheck) {
    guestSpan(testCase.address, testCase.warmCheckLength).fill(0xcc);
  }
  const warmBaseline = guestSpan(
    testCase.address,
    testCase.warmCheckLength ?? warmPayload.length,
  ).slice();
  instance.exports.run(FRAME);
  assert.equal(view.getUint8(Number(FRAME) + OFF_FAULT), 0,
    `${testCase.name}: writable hot-page store must complete`);
  if (!testCase.skipWarmPayloadCheck) {
    assert.deepEqual(Array.from(guestSpan(testCase.address, warmPayload.length)),
      Array.from(warmPayload), `${testCase.name}: writable setPageEntry must route the store`);
  } else {
    assert.notDeepEqual(
      Array.from(guestSpan(testCase.address, testCase.warmCheckLength)),
      Array.from(warmBaseline),
      `${testCase.name}: writable setPageEntry must mutate guest memory`,
    );
  }

  const guardedPayload = setFrame('guarded');
  guardBaseline = new Uint8Array(memory.buffer, DATA_BASE, 0x2000).slice();
  initPageEntries(true);
  guardActive = true;
  guardMode = testCase.guardMode;
  assert.equal(view.getBigUint64(
    PAGE_CACHE_BASE + Number(((GUEST_PAGE0 >> 7n) ^ (GUEST_PAGE0 >> 21n)) & BigInt(PAGE_CACHE_MASK)) + ENTRY_PERMS,
    true,
  ) & 2n, 0n, `${testCase.name}: guard transition must revoke the warmed write grant`);
  const beginBefore = stats.begin;
  const commitBefore = stats.commit;
  instance.exports.run(FRAME);
  assert.equal(stats.begin - beginBefore, testCase.expectedGuardBegins ?? 1,
    `${testCase.name}: guarded hot-page store must enter begin_v1 before mutation`);
  assert.equal(stats.kinds.at(-1), ACCESS_KIND[testCase.expectedAccess ?? testCase.access],
    `${testCase.name}: write access kind must be preserved`);
  if (testCase.expectedBeginLength !== undefined) {
    assert.equal(stats.beginLengths.at(-1), testCase.expectedBeginLength,
      `${testCase.name}: complete store span must be preflighted before mutation`);
  }
  const rejected = guardMode === 'reject';
  assert.equal(view.getUint8(Number(FRAME) + OFF_FAULT), rejected ? 1 : 0,
    `${testCase.name}: reject must set the guest fault before returning`);
  if (rejected) {
    assert.equal(stats.commit, commitBefore,
      `${testCase.name}: rejected store must not commit`);
    assert.deepEqual(Array.from(guestSpan(testCase.address, guardedPayload.length)),
      Array.from(guardBaseline.subarray(hostOffset(testCase.address, guardedPayload.length) - DATA_BASE,
        hostOffset(testCase.address, guardedPayload.length) - DATA_BASE + guardedPayload.length)),
      `${testCase.name}: REJECT must preserve every guest byte`);
  } else if (guardMode === 'retry') {
    assert.equal(stats.commit - commitBefore, 1,
      `${testCase.name}: allowed store must commit exactly once`);
    if (testCase.skipGuardPayloadCheck) {
      const writeLength = testCase.expectedWriteLength ?? guardedPayload.length;
      assert.notDeepEqual(
        Array.from(guestSpan(testCase.address, writeLength)),
        Array.from(guardBaseline.subarray(
          hostOffset(testCase.address, writeLength) - DATA_BASE,
          hostOffset(testCase.address, writeLength) - DATA_BASE + writeLength,
        )),
        `${testCase.name}: committed store must change guest bytes`,
      );
    } else {
      assert.deepEqual(Array.from(guestSpan(testCase.address, guardedPayload.length)),
        Array.from(guardedPayload), `${testCase.name}: committed payload must match`);
    }
  } else {
    assert.equal(stats.commit, commitBefore,
      `${testCase.name}: transient store must not claim a token commit`);
    assert.equal(pageFlags & PAGE_FLAG_CODE_GUARD, 0,
      `${testCase.name}: TRANSIENT must demote the page before writing`);
    const writeLength = testCase.expectedWriteLength ?? guardedPayload.length;
    if (testCase.skipGuardPayloadCheck) {
      assert.notDeepEqual(
        Array.from(guestSpan(testCase.address, writeLength)),
        Array.from(guardBaseline.subarray(
          hostOffset(testCase.address, writeLength) - DATA_BASE,
          hostOffset(testCase.address, writeLength) - DATA_BASE + writeLength,
        )),
        `${testCase.name}: transiently allowed store must change guest bytes`,
      );
    } else {
      assert.deepEqual(Array.from(guestSpan(testCase.address, guardedPayload.length)),
        Array.from(guardedPayload), `${testCase.name}: transient payload must match`);
    }
  }
  const spanPages = ((testCase.address & 4095n) + BigInt(guardedPayload.length) > 4096n) ? 2 : 1;
  console.log(`MTRACK_HOT_PAGE_${testCase.marker}=PASS address=0x${testCase.address.toString(16)} warmed=1 revoked=1 pages=${spanPages} begin=${stats.begin - beginBefore} commit=${stats.commit - commitBefore} reject=${rejected ? 1 : 0} transition=${guardMode} bytes_before_begin=unchanged`);
}

function xaddStatusFlags(left, right, width) {
  const mask = (1n << BigInt(width)) - 1n;
  left &= mask;
  right &= mask;
  const wide = left + right;
  const result = wide & mask;
  const sign = 1n << BigInt(width - 1);
  let lowByte = Number(result & 0xffn);
  let parity = 0;
  while (lowByte !== 0) {
    parity ^= lowByte & 1;
    lowByte >>>= 1;
  }
  let flags = wide > mask ? 1 : 0;
  if (parity === 0) flags |= 0x4;
  if (((left ^ right ^ result) & 0x10n) !== 0n) flags |= 0x10;
  if (result === 0n) flags |= 0x40;
  if ((result & sign) !== 0n) flags |= 0x80;
  if (((~(left ^ right) & (left ^ result)) & sign) !== 0n) flags |= 0x800;
  return BigInt(flags);
}

function runXaddWidthCase(compilerModule, width, mode, forceCarry = false) {
  const encoding = {
    8: {bytes: 'f00fc00f', high: 0x1122334455667700n, old: 0x7fn, next: 0x80n},
    16: {bytes: '66f00fc10f', high: 0x1122334455660000n, old: 0x7fffn, next: 0x8000n},
    // Match the Linux `lock xaddl` probe exactly: ECX=3, [RDI]=10.
    32: {bytes: 'f00fc10f', high: 0n, old: 10n, next: 13n},
    64: {bytes: 'f0480fc10f', high: 0n, old: 0x7fffffffffffffffn, next: 0x8000000000000000n},
  }[width];
  assert(encoding, `unsupported XADD width ${width}`);

  const memory = new WebAssembly.Memory({
    address: 'i64', shared: true, initial: 128n, maximum: 128n,
  });
  const view = new DataView(memory.buffer);
  const pc = GUEST_PAGE0 + 0x100n;
  const xaddPC = pc + 3n;
  const target = GUEST_PAGE0 + 0x300n;
  const frameWarm = FRAME;
  const frameGuarded = FRAME + 0x10000n;
  const byteWidth = width / 8;
  const valueMask = (1n << BigInt(width)) - 1n;
  const old = forceCarry ? valueMask : encoding.old;
  const input = forceCarry
    ? (encoding.high | 1n)
    : (width === 32 ? 3n : (encoding.high | 1n));
  const next = (old + (input & valueMask)) & valueMask;
  const expectedRegister = width === 32
    ? old
    : (input & ~valueMask) | old;
  const expectedStatusFlags = xaddStatusFlags(old, input, width);
  const caseName = forceCarry ? 'carry-out-1' : 'carry-out-0';
  const stage2 = mode === 'stage2';
  const instructionBytes = encoding.bytes + (stage2 ? 'ffc0' : '');
  const instructionCount = stage2 ? 2 : 1;

  const slotFor = (page) => PAGE_CACHE_BASE + Number(
    ((page >> 7n) ^ (page >> 21n)) & BigInt(PAGE_CACHE_MASK));
  const pageWriteEnabled = (page) =>
    (view.getBigUint64(slotFor(page) + ENTRY_PERMS, true) & 2n) !== 0n;
  const readBytes = (address, length) => {
    const relative = address - GUEST_PAGE0;
    assert(relative >= 0n && relative + BigInt(length) <= 0x2000n);
    return new Uint8Array(memory.buffer,
      DATA_BASE + Number(relative), length);
  };
  const loadLE = (address, length) => {
    let value = 0n;
    const bytes = readBytes(address, length);
    for (let index = bytes.length - 1; index >= 0; --index)
      value = (value << 8n) | BigInt(bytes[index]);
    return value;
  };
  const stats = {begins: 0, commits: 0, lengths: [], kinds: []};
  let guardActive = false;
  let guardPageFlags = 0;
  let guardBaseline = null;
  let nextToken = 1n;

  const markRedispatch = (state) => {
    const offset = Number(state);
    view.setUint8(offset + OFF_FAULT, 1);
    view.setUint8(offset + OFF_FAULT + 1, 0);
    view.setUint8(offset + OFF_FAULT + 2, 0);
    view.setUint8(offset + OFF_FAULT + 3, 0x53);
    view.setUint16(offset + OFF_FAULT + 4, 0x5802, true);
  };

  function writeGuest(address, payload, state, accessKind) {
    const touchedPage = address & ~0xfffn;
    const guarded = guardActive && touchedPage === GUEST_PAGE0 &&
      (guardPageFlags & PAGE_FLAG_CODE_GUARD) !== 0;
    if (!guarded) {
      readBytes(address, payload.length).set(payload);
      return true;
    }

    assert(guardBaseline, `XADD${width} ${mode}: guarded write requires a baseline`);
    const relative = Number(address - GUEST_PAGE0);
    assert.deepEqual(
      Array.from(readBytes(address, payload.length)),
      Array.from(guardBaseline.subarray(relative, relative + payload.length)),
      `XADD${width} ${mode}: memory changed before pre-write begin`,
    );
    stats.begins++;
    stats.lengths.push(payload.length);
    stats.kinds.push(ACCESS_KIND[accessKind]);
    const token = nextToken++;
    readBytes(address, payload.length).set(payload);
    stats.commits++;
    assert(token > 0n);
    if (stage2) markRedispatch(state);
    return true;
  }

  const runBlock = (bytes, address, frame, limit = 1) => {
    const compiled = compileModeResult(compilerModule, bytes, mode, limit, address);
    const moduleBytes = compiled.block;
    if (stage2 && width === 8 && bytes === instructionBytes) {
      console.log(`WAFEX_STAGE2_XADD8_CARRY_TRACE=${JSON.stringify(compiled.telemetry.stage2CarryTrace)}`);
    }
    if (stage2) {
      assert.equal(compiled.telemetry.decoded, limit,
        `XADD${width} ${mode}: Stage 2 must retain the full requested prefix`);
    }
    assert(WebAssembly.validate(moduleBytes), `XADD${width} ${mode}: block validates`);
    const wasmModule = new WebAssembly.Module(moduleBytes);
    const runtime = Object.fromEntries(WebAssembly.Module.imports(wasmModule)
      .filter(({module: source, kind}) => source === 'env' && kind === 'function')
      .map(({name}) => [name, () => 0n]));
    runtime.WafexMemoryLoad = (addressValue, _state, length) =>
      loadLE(BigInt(addressValue), Number(length));
    runtime.WafexMemoryStore = (addressValue, value, state, length) =>
      writeGuest(BigInt(addressValue), toBytes(value, Number(length)),
        BigInt(state), 'scalar');
    runtime.WafexMemoryAtomic = (addressValue, deltaValue, _expected, state, length) => {
      const byteLength = Number(length);
      const mask = (1n << BigInt(byteLength * 8)) - 1n;
      const old = loadLE(BigInt(addressValue), byteLength);
      const next = (old + (BigInt(deltaValue) & mask)) & mask;
      writeGuest(BigInt(addressValue), toBytes(next, byteLength),
        BigInt(state), 'atomic');
      return old;
    };
    const vector = buildVectorBridge(
      memory,
      (addressValue, length) => readBytes(BigInt(addressValue), Number(length)).slice(),
      (addressValue, payload) =>
        writeGuest(BigInt(addressValue), payload, FRAME, 'vector'),
    );
    runtime.WafexMemoryLoadVector = vector.load_vec;
    runtime.WafexMemoryStoreVector = vector.store_vec;
    for (const {name, kind} of WebAssembly.Module.imports(wasmModule)) {
      if (kind === 'function' && !Object.hasOwn(runtime, name)) runtime[name] = () => 0n;
    }
    const instance = instantiateMemoryBlock(wasmModule, memory, runtime, {
      general: true, hoistFastMem: true,
    });
    view.setUint32(Number(frame) + OFF_BUDGET, limit, true);
    instance.exports.run(frame);
  };

  const initializeFrame = (frame, address) => {
    view.setBigUint64(Number(frame) + OFF_RIP, address, true);
    view.setBigUint64(Number(frame) + OFF_PCACHE, BigInt(PAGE_CACHE_BASE), true);
    view.setBigUint64(Number(frame) + OFF_EPOCH, (1n << 32n) | 1n, true);
    view.setUint8(Number(frame) + OFF_FAULT, 0);
    for (let index = 0; index < 16; ++index)
      view.setBigUint64(Number(frame) + OFF_GPR + index * 8, 0n, true);
    view.setBigUint64(Number(frame) + OFF_GPR + 4 * 8, GUEST_PAGE1 + 0x800n, true);
    view.setBigUint64(Number(frame) + OFF_GPR + 7 * 8, target, true);
    view.setBigUint64(Number(frame) + OFF_GPR + 1 * 8, input, true);
    view.setBigUint64(Number(frame) + OFF_GPR, 0x1234n, true);
  };

  const initializeTarget = () => readBytes(target, byteWidth).set(toBytes(old, byteWidth));
  const expectedTarget = next;
  setPageEntry(view, GUEST_PAGE0, DATA_BASE, 3);
  setPageEntry(view, GUEST_PAGE1, DATA_BASE + 0x1000, 3);
  initializeFrame(frameWarm, pc);
  runBlock('9c', pc, frameWarm, 1);
  runBlock('415a', pc + 1n, frameWarm, 1);
  const warmInitialFlags = view.getBigUint64(Number(frameWarm) + OFF_GPR + 10 * 8, true);
  initializeTarget();
  initializeFrame(frameWarm, xaddPC);
  runBlock(instructionBytes, xaddPC, frameWarm, instructionCount);
  assert.equal(view.getBigUint64(Number(frameWarm) + OFF_GPR + 8, true), expectedRegister,
    `XADD${width} ${mode}: writable run must return the exact old value`);
  assert.equal(loadLE(target, byteWidth), expectedTarget,
    `XADD${width} ${mode}: writable run must update memory at the selected width`);
  const xaddNextRip = xaddPC +
    BigInt(byteWidth === 1 ? 4 : byteWidth === 2 ? 5 : byteWidth === 4 ? 4 : 5);
  assert.equal(view.getBigUint64(Number(frameWarm) + OFF_RIP, true),
    xaddNextRip + (stage2 ? 2n : 0n),
    `XADD${width} ${mode}: writable run must publish the full compiled RIP`);
  if (stage2) {
    assert.equal(view.getBigUint64(Number(frameWarm) + OFF_GPR, true), 0x1235n,
      `XADD${width} ${mode}: unguarded fast path must execute the following INC`);
  }

  if (mode === 'off') {
    const warmNextRip = xaddPC +
      BigInt(byteWidth === 1 ? 4 : byteWidth === 2 ? 5 : byteWidth === 4 ? 4 : 5);
    runBlock('9c', warmNextRip, frameWarm, 1);
    runBlock('415a', warmNextRip + 1n, frameWarm, 1);
    const warmActualFlags = view.getBigUint64(Number(frameWarm) + OFF_GPR + 10 * 8, true);
    assert.equal(warmActualFlags, (warmInitialFlags & ~0x8d5n) | expectedStatusFlags,
      `XADD${width} off: full RFLAGS must match x86 ADD semantics`);
    console.log(`WAFEX_XADD_WIDTH_${width}_OFF=PASS old=exact memory=exact flags=exact rip=exact`);
    return;
  }

  assert(pageWriteEnabled(GUEST_PAGE0),
    `XADD${width} ${mode}: warm page entry must initially grant writes`);
  initializeTarget();
  initializeFrame(frameGuarded, pc);
  setPageEntry(view, GUEST_PAGE0, DATA_BASE, 1);
  setPageEntry(view, GUEST_PAGE1, DATA_BASE + 0x1000, 3);
  assert.equal(pageWriteEnabled(GUEST_PAGE0), false,
    `XADD${width} ${mode}: guard transition must revoke the warmed write grant`);
  guardPageFlags = PAGE_FLAG_CODE_GUARD;
  guardBaseline = new Uint8Array(memory.buffer, DATA_BASE, 0x2000).slice();
  guardActive = true;

  runBlock('9c', pc, frameGuarded, 1);
  assert.equal(view.getBigUint64(Number(frameGuarded) + OFF_RIP, true), pc + 1n,
    `XADD${width} ${mode}: PUSHFQ must advance exactly one byte`);
  runBlock('415a', pc + 1n, frameGuarded, 1);
  const initialFlags = view.getBigUint64(Number(frameGuarded) + OFF_GPR + 10 * 8, true);
  assert.equal(view.getBigUint64(Number(frameGuarded) + OFF_RIP, true), pc + 3n);

  const guardedXaddPC = pc + 3n;
  view.setBigUint64(Number(frameGuarded) + OFF_RIP, guardedXaddPC, true);
  view.setBigUint64(Number(frameGuarded) + OFF_GPR + 1 * 8, input, true);
  view.setBigUint64(Number(frameGuarded) + OFF_GPR + 7 * 8, target, true);
  view.setBigUint64(Number(frameGuarded) + OFF_GPR, 0x1234n, true);
  runBlock(instructionBytes, guardedXaddPC, frameGuarded, instructionCount);
  const committedNzcv = view.getUint32(Number(frameGuarded) + OFF_NZCV, true);
  const guardedNextRip = guardedXaddPC +
    BigInt(byteWidth === 1 ? 4 : byteWidth === 2 ? 5 : byteWidth === 4 ? 4 : 5);
  assert.equal(view.getBigUint64(Number(frameGuarded) + OFF_RIP, true), guardedNextRip,
    `XADD${width} ${mode}: guarded commit must resume at exact next RIP`);
  assert.equal(view.getBigUint64(Number(frameGuarded) + OFF_GPR + 8, true), expectedRegister,
    `XADD${width} ${mode}: guarded commit must publish the exact old value`);
  assert.equal(loadLE(target, byteWidth), expectedTarget,
    `XADD${width} ${mode}: guarded commit must update the exact memory width`);
  assert.equal(stats.begins, 1, `XADD${width} ${mode}: exactly one pre-write begin`);
  assert.equal(stats.commits, 1, `XADD${width} ${mode}: exactly one post-write commit`);
  assert.equal(stats.lengths[0], byteWidth,
    `XADD${width} ${mode}: pre-write span must match the operand width`);
  assert.equal(stats.kinds[0], ACCESS_KIND.atomic,
    `XADD${width} ${mode}: access kind must remain atomic`);

  let stage2ExitFlagBytes = '';
  if (stage2) {
    console.log(`WAFEX_XADD_STAGE2_RAW_FLAGS width=${width} case=${caseName} nzcv=0x${committedNzcv.toString(16)} cf=${(committedNzcv >>> 29) & 1}`);
    assert.equal(view.getBigUint64(Number(frameGuarded) + OFF_GPR, true), 0x1234n,
      `XADD${width} ${mode}: following instruction must not run after guarded commit`);
    assert.equal(view.getUint16(Number(frameGuarded) + OFF_FAULT + 4, true), 0x5802,
      `XADD${width} ${mode}: guarded commit must use the redispatch exit`);
    stage2ExitFlagBytes = Array.from(new Uint8Array(memory.buffer, Number(frameGuarded) + 1008, 48),
      (byte) => byte.toString(16).padStart(2, '0')).join('');
    for (let offset = OFF_FAULT; offset < OFF_FAULT + 6; ++offset)
      view.setUint8(Number(frameGuarded) + offset, 0);
  }

  runBlock('9c', guardedNextRip, frameGuarded, 1);
  runBlock('415a', guardedNextRip + 1n, frameGuarded, 1);
  const actualFlags = view.getBigUint64(Number(frameGuarded) + OFF_GPR + 10 * 8, true);
  const expectedFlags = (initialFlags & ~0x8d5n) | expectedStatusFlags;
  if (stage2) {
    console.log(`WAFEX_XADD_STAGE2_FLAG_TRACE width=${width} case=${caseName} initial=0x${initialFlags.toString(16)} exit_frame=${stage2ExitFlagBytes} observed=0x${actualFlags.toString(16)} expected=0x${expectedFlags.toString(16)}`);
  }
  assert.equal(actualFlags, expectedFlags,
    `XADD${width} ${mode}: full RFLAGS must match x86 ADD semantics`);
  const exactOperands = width === 32 && !forceCarry ? ' input=3 old=10 memory=13' : '';
  console.log(`WAFEX_XADD_WIDTH_${width}_${mode.toUpperCase()}${forceCarry ? '_CF1' : ''}=PASS${exactOperands} old=exact memory=exact flags=0x${actualFlags.toString(16)} rip=exact begin=1 commit=1`);
}

function runStage2CrossPageStore(compilerModule, reject) {
  const mode = 'stage2';
  const memory = new WebAssembly.Memory({
    address: 'i64', shared: true, initial: 128n, maximum: 128n,
  });
  const view = new DataView(memory.buffer);
  const pc = GUEST_PAGE0 + 0x100n;
  const target = GUEST_PAGE0 + 0xffcn;
  const frame = FRAME;
  const bytes = '488907ffc0'; // MOV [RDI], RAX; INC EAX (must not run after commit).
  const moduleBytes = compileModeBlock(compilerModule, bytes, mode, 2, pc);
  assert(WebAssembly.validate(moduleBytes), 'Stage 2 cross-page store must validate');
  const wasmModule = new WebAssembly.Module(moduleBytes);
  const imports = WebAssembly.Module.imports(wasmModule);
  const stats = {begin: 0, commit: 0, length: 0, accessKind: 0};
  const baseline = new Uint8Array(8).map((_, index) => 0x20 + index);
  let guardActive = false;
  const span = (address, length) => {
    const relative = BigInt(address) - GUEST_PAGE0;
    assert(relative >= 0n && relative + BigInt(length) <= 0x2000n);
    return new Uint8Array(memory.buffer, DATA_BASE + Number(relative), length);
  };
  const write = (address, value, state, length) => {
    const requested = Number(length);
    const address64 = BigInt(address);
    if (!guardActive) {
      span(address64, requested).set(toBytes(value, requested));
      return;
    }
    assert.equal(address64, target, 'cross-page store must begin at the selected unaligned VA');
    assert.equal(requested, 8, 'cross-page store must describe the full 8-byte span');
    const before = span(address64, requested).slice();
    assert.deepEqual(Array.from(before), Array.from(baseline),
      'cross-page store must preserve both pages until pre-write begin');
    stats.begin++;
    stats.length = requested;
    stats.accessKind = ACCESS_KIND.scalar;
    if (reject) {
      view.setUint8(Number(state) + OFF_FAULT, 1);
      view.setUint8(Number(state) + OFF_FAULT + 1, 14);
      view.setUint8(Number(state) + OFF_FAULT + 2, 14);
      view.setUint8(Number(state) + OFF_FAULT + 3, 14);
      view.setUint16(Number(state) + OFF_FAULT + 4, 2, true);
      return;
    }
    span(address64, requested).set(toBytes(value, requested));
    stats.commit++;
    view.setUint8(Number(state) + OFF_FAULT, 1);
    view.setUint8(Number(state) + OFF_FAULT + 1, 0);
    view.setUint8(Number(state) + OFF_FAULT + 2, 0);
    view.setUint8(Number(state) + OFF_FAULT + 3, 0x53);
    view.setUint16(Number(state) + OFF_FAULT + 4, 0x5802, true);
  };
  const runtime = Object.fromEntries(imports
    .filter(({module: source, kind}) => source === 'env' && kind === 'function')
    .map(({name}) => [name, () => 0n]));
  runtime.WafexMemoryStore = write;
  runtime.WafexMemoryLoad = (address, _state, length) => {
    let value = 0n;
    const current = span(BigInt(address), Number(length));
    for (let index = current.length - 1; index >= 0; --index)
      value = (value << 8n) | BigInt(current[index]);
    return value;
  };
  const vector = buildVectorBridge(memory,
    (address, length) => span(BigInt(address), Number(length)).slice(),
    (address, payload) => span(BigInt(address), payload.length).set(payload));
  runtime.WafexMemoryLoadVector = vector.load_vec;
  runtime.WafexMemoryStoreVector = vector.store_vec;
  for (const {name, kind} of imports) {
    if (kind === 'function' && !Object.hasOwn(runtime, name)) runtime[name] = () => 0n;
  }
  const instance = instantiateMemoryBlock(wasmModule, memory, runtime, {
    general: true, hoistFastMem: true,
  });

  setPageEntry(view, GUEST_PAGE0, DATA_BASE, 3);
  setPageEntry(view, GUEST_PAGE1, DATA_BASE + 0x1000, 3);
  span(target, 8).set(baseline);
  view.setBigUint64(Number(frame) + OFF_RIP, pc, true);
  view.setBigUint64(Number(frame) + OFF_PCACHE, BigInt(PAGE_CACHE_BASE), true);
  view.setBigUint64(Number(frame) + OFF_EPOCH, (1n << 32n) | 1n, true);
  view.setBigUint64(Number(frame) + OFF_GPR + 7 * 8, target, true);
  view.setBigUint64(Number(frame) + OFF_GPR, 0x1122334455667788n, true);
  view.setUint32(Number(frame) + OFF_BUDGET, 2, true);
  const warm = view.getBigUint64(Number(frame) + OFF_GPR, true);
  instance.exports.run(frame);
  assert.deepEqual(Array.from(span(target, 8)), Array.from(toBytes(warm, 8)),
    'writable Stage 2 span must store across both pages');

  span(target, 8).set(baseline);
  view.setBigUint64(Number(frame) + OFF_RIP, pc, true);
  view.setBigUint64(Number(frame) + OFF_GPR + 7 * 8, target, true);
  view.setBigUint64(Number(frame) + OFF_GPR, 0xa1a2a3a4a5a6a7a8n, true);
  view.setUint32(Number(frame) + OFF_BUDGET, 2, true);
  const attempted = view.getBigUint64(Number(frame) + OFF_GPR, true);
  const flagsBefore = new Uint8Array(memory.buffer, Number(frame) + 1008, 48).slice();
  setPageEntry(view, GUEST_PAGE0, DATA_BASE, 1);
  setPageEntry(view, GUEST_PAGE1, DATA_BASE + 0x1000, 1);
  assert.equal((view.getBigUint64(slotForPage(GUEST_PAGE0) + ENTRY_PERMS, true) & 2n), 0n);
  assert.equal((view.getBigUint64(slotForPage(GUEST_PAGE1) + ENTRY_PERMS, true) & 2n), 0n);
  guardActive = true;
  instance.exports.run(frame);

  assert.equal(stats.begin, 1, 'cross-page preflight must begin exactly once');
  assert.equal(stats.length, 8, 'cross-page preflight must cover the entire store');
  assert.equal(stats.accessKind, ACCESS_KIND.scalar);
  assert.equal(stats.commit, reject ? 0 : 1);
  assert.equal(view.getBigUint64(Number(frame) + OFF_RIP, true), reject ? pc : pc + 3n,
    'cross-page rejection faults at the store; commit redispatches at the next RIP');
  assert.equal(view.getBigUint64(Number(frame) + OFF_GPR, true), attempted,
    'the following INC must not execute after a guarded cross-page store');
  assert.deepEqual(Array.from(new Uint8Array(memory.buffer, Number(frame) + 1008, 48)),
    Array.from(flagsBefore), 'cross-page store exit must preserve the exact guest flags');
  assert.deepEqual(Array.from(span(target, 8)), Array.from(reject ? baseline : toBytes(attempted, 8)),
    reject ? 'rejected cross-page store must leave zero bytes changed'
      : 'committed cross-page store must update both pages atomically');
  console.log(`MTRACK_STAGE2_CROSS_PAGE_${reject ? 'REJECT' : 'COMMIT'}=PASS span=8 begin=1 commit=${stats.commit} next_rip=${reject ? 'fault' : 'exact'} flags=preserved partial_write=0 stale_next_insn=0`);
}

function runStage2MultiWriterFastPath(compilerModule) {
  const memory = new WebAssembly.Memory({
    address: 'i64', shared: true, initial: 128n, maximum: 128n,
  });
  const view = new DataView(memory.buffer);
  const pc = GUEST_PAGE0 + 0x100n;
  const dataPageTarget = GUEST_PAGE1 + 0x300n;
  const initialStack = GUEST_PAGE1 + 0x800n;
  const fastBytes = '5048890f4883f8017407bb11000000eb05bb22000000';
  const fastStats = {storeHelpers: 0, begin: 0, commit: 0, redispatch: 0};
  const fastCompile = compileModeResult(compilerModule, fastBytes, 'stage2', 7, pc);
  assert.equal(fastCompile.telemetry.decoded, 7,
    'Stage 2 must compile through both writers and the final branch target');
  const fastModule = new WebAssembly.Module(fastCompile.block);
  const span = (address, length) => {
    const relative = BigInt(address) - GUEST_PAGE0;
    assert(relative >= 0n && relative + BigInt(length) <= 0x2000n,
      'Stage 2 multi-writer span must have mapped backing');
    return new Uint8Array(memory.buffer, DATA_BASE + Number(relative), length);
  };
  const writeHelpers = new Set(['WafexMemoryStore']);
  const makeRuntime = (module, stats, guardState) => {
    // hoistFastMem instantiates the complete helper module, which imports all
    // four scalar/vector fallbacks even when this block only writes scalars.
    // Keep unused fallbacks callable so helper construction reaches the block.
    const runtime = {
      WafexMemoryLoad: () => 0n,
      WafexMemoryStore: () => 0n,
      WafexMemoryLoadVector: () => 0n,
      WafexMemoryStoreVector: () => 0n,
    };
    for (const {name, kind} of WebAssembly.Module.imports(module)) {
      if (kind !== 'function') continue;
      if (writeHelpers.has(name)) {
        runtime[name] = (address, value, state, length) => {
          stats.storeHelpers++;
          const address64 = BigInt(address);
          const width = Number(length);
          const payload = toBytes(value, width);
          const guarded = guardState.active &&
            (address64 & ~0xfffn) === GUEST_PAGE0 && guardState.codeGuard;
          if (guarded) {
            assert(guardState.baseline,
              'guarded Stage 2 store must capture the pre-write baseline');
            assert.deepEqual(Array.from(span(address64, width)),
              Array.from(guardState.baseline.subarray(
                Number(address64 - GUEST_PAGE0), Number(address64 - GUEST_PAGE0) + width)),
              'Stage 2 write bytes changed before the pre-write callback');
            stats.begin++;
            if (guardState.reject) {
              stats.reject = (stats.reject ?? 0) + 1;
              const frame = Number(state);
              view.setUint8(frame + OFF_FAULT, 1);
              view.setUint8(frame + OFF_FAULT + 1, 14);
              view.setUint8(frame + OFF_FAULT + 2, 14);
              view.setUint8(frame + OFF_FAULT + 3, 14);
              view.setUint16(frame + OFF_FAULT + 4, 2, true);
              return 0n;
            }
            span(address64, width).set(payload);
            stats.commit++;
            stats.redispatch++;
            const frame = Number(state);
            view.setUint8(frame + OFF_FAULT, 1);
            view.setUint8(frame + OFF_FAULT + 1, 0);
            view.setUint8(frame + OFF_FAULT + 2, 0);
            view.setUint8(frame + OFF_FAULT + 3, 0x53);
            view.setUint16(frame + OFF_FAULT + 4, 0x5802, true);
            return 0n;
          }
          span(address64, width).set(payload);
          return 0n;
        };
      } else if (/^WafexFastMemStore/.test(name)) {
        runtime[name] = () => {
          stats.storeHelpers++;
          return 0n;
        };
      } else {
        runtime[name] = () => 0n;
      }
    }
    return runtime;
  };
  const initFrame = (frame, address, rdi, rcx, rax = 1n, budget = 6) => {
    const base = Number(frame);
    view.setBigUint64(base + OFF_RIP, address, true);
    view.setBigUint64(base + OFF_PCACHE, BigInt(PAGE_CACHE_BASE), true);
    view.setBigUint64(base + OFF_EPOCH, (1n << 32n) | 1n, true);
    view.setUint32(base + OFF_BUDGET, budget, true);
    view.setUint8(base + OFF_FAULT, 0);
    for (let index = 0; index < 16; ++index)
      view.setBigUint64(base + OFF_GPR + index * 8, 0n, true);
    view.setBigUint64(base + OFF_GPR, rax, true);
    view.setBigUint64(base + OFF_GPR + 1 * 8, rcx, true);
    view.setBigUint64(base + OFF_GPR + 3 * 8, 0x20n, true);
    view.setBigUint64(base + OFF_GPR + 7 * 8, rdi, true);
    view.setBigUint64(base + OFF_GPR + 10 * 8, 0n, true);
    view.setBigUint64(base + OFF_GPR + 4 * 8, initialStack, true);
  };

  setPageEntry(view, GUEST_PAGE0, DATA_BASE, 3);
  setPageEntry(view, GUEST_PAGE1, DATA_BASE + 0x1000, 3);
  const fastInstance = instantiateMemoryBlock(fastModule, memory,
    makeRuntime(fastModule, fastStats, {active: false, codeGuard: false, baseline: null}),
    {general: true, hoistFastMem: true});
  const fastValue = 0x1122334455667788n;
  initFrame(FRAME, pc, dataPageTarget, fastValue, 1n, 7);
  fastInstance.exports.run(FRAME);
  assert.equal(view.getBigUint64(Number(FRAME) + OFF_RIP, true), pc + 22n,
    'Stage 2 normal write block must complete through its branch target');
  assert.equal(view.getBigUint64(Number(FRAME) + OFF_GPR + 4 * 8, true), initialStack - 8n,
    'Stage 2 normal stack push must commit');
  assert.equal(view.getBigUint64(Number(FRAME) + OFF_GPR + 3 * 8, true), 0x22n,
    'Stage 2 taken flag-dependent branch must select its target');
  assert.equal(view.getBigUint64(Number(FRAME) + OFF_GPR, true), 1n,
    'Stage 2 fast branch must preserve the compared register');
  assert.equal(view.getBigUint64(Number(FRAME) + OFF_GPR + 10 * 8, true), 0n,
    'Stage 2 fast path must retain the entry flags until the block exit');
  assert.equal(view.getUint8(Number(FRAME) + OFF_FAULT), 0,
    'Stage 2 normal data writes must not redispatch');
  assert.deepEqual(Array.from(span(initialStack - 8n, 8)), Array.from(toBytes(1n, 8)),
    'Stage 2 normal stack write must store exact bytes');
  assert.deepEqual(Array.from(span(dataPageTarget, 8)), Array.from(toBytes(fastValue, 8)),
    'Stage 2 normal heap write must store exact bytes');
  assert.equal(fastStats.storeHelpers, 0,
    'Stage 2 hot normal stack/data writes must stay on the inline fast path');
  assert.equal(fastStats.begin, 0);
  assert.equal(fastStats.commit, 0);
  assert.equal(fastStats.redispatch, 0);
  const untakenFrame = FRAME + 0x10000n;
  initFrame(untakenFrame, pc, dataPageTarget, fastValue, 2n, 7);
  fastInstance.exports.run(untakenFrame);
  assert.equal(view.getBigUint64(Number(untakenFrame) + OFF_RIP, true), pc + 22n,
    'Stage 2 not-taken branch must finish at the same exact block end');
  assert.equal(view.getBigUint64(Number(untakenFrame) + OFF_GPR + 3 * 8, true), 0x11n,
    'Stage 2 not-taken flag-dependent branch must preserve its distinct output');
  assert.equal(fastStats.storeHelpers, 0);
  assert.equal(fastStats.begin, 0);
  assert.equal(fastStats.commit, 0);
  assert.equal(fastStats.redispatch, 0);
  console.log('MTRACK_STAGE2_MULTIWRITER_FASTPATH=PASS decoded=7 writers=2 inline=1 write_begin=0 write_commit=0 early_redispatch=0 branch=taken-and-not-taken-exact');

  const guardedBytes = '504883f80148890fffc341ba01000000';
  const guardedCompile = compileModeResult(compilerModule, guardedBytes, 'stage2', 5, pc);
  assert.equal(guardedCompile.telemetry.decoded, 5,
    'Stage 2 guarded multi-writer block must retain instructions after writer two');
  const guardedModule = new WebAssembly.Module(guardedCompile.block);
  const guardedStats = {storeHelpers: 0, begin: 0, commit: 0, redispatch: 0};
  const guardedTarget = GUEST_PAGE0 + 0x500n;
  const warmCode = 0x90909000000013b8n; // b8 13 00 00 00 90 90 90 (mov eax,19)
  const newCode = 0x9090900000002ab8n; // b8 2a 00 00 00 90 90 90 (mov eax,42)
  const originalCode = new Uint8Array(8).fill(0xcc);
  span(guardedTarget, originalCode.length).set(originalCode);
  const guardState = {active: false, codeGuard: false, baseline: null};
  const guardedInstance = instantiateMemoryBlock(guardedModule, memory,
    makeRuntime(guardedModule, guardedStats, guardState), {general: true, hoistFastMem: true});

  setPageEntry(view, GUEST_PAGE0, DATA_BASE, 3);
  setPageEntry(view, GUEST_PAGE1, DATA_BASE + 0x1000, 3);
  assert((view.getBigUint64(slotForPage(GUEST_PAGE0) + ENTRY_PERMS, true) & 2n) !== 0n,
    'Stage 2 hot code page must start with a writable warm grant');
  initFrame(FRAME, pc, guardedTarget, warmCode, 1n, 5);
  guardedInstance.exports.run(FRAME);
  assert.equal(view.getBigUint64(Number(FRAME) + OFF_RIP, true), pc + 16n,
    'Stage 2 writable multi-writer warm run must execute all five instructions');
  assert.equal(guardedStats.storeHelpers, 0,
    'Stage 2 writable warm stack and data stores must stay inline');
  assert.equal(guardedStats.begin, 0);
  assert.equal(guardedStats.commit, 0);
  assert.equal(guardedStats.redispatch, 0);
  assert.deepEqual(Array.from(span(initialStack - 8n, 8)), Array.from(toBytes(1n, 8)),
    'Stage 2 warm run must commit its normal stack write');
  assert.deepEqual(Array.from(span(guardedTarget, 8)), Array.from(toBytes(warmCode, 8)),
    'Stage 2 writable warm store must seed the code page before guard transition');

  initFrame(FRAME, pc, guardedTarget, newCode, 1n, 5);
  setPageEntry(view, GUEST_PAGE0, DATA_BASE, 1);
  assert.equal((view.getBigUint64(slotForPage(GUEST_PAGE0) + ENTRY_PERMS, true) & 2n), 0n,
    'Stage 2 guard transition must synchronously revoke the warmed write grant');
  guardState.active = true;
  guardState.codeGuard = true;
  guardState.baseline = new Uint8Array(memory.buffer, DATA_BASE, 0x2000).slice();
  guardedInstance.exports.run(FRAME);
  const storeNextRip = pc + 8n;
  assert.equal(guardedStats.begin, 1,
    'guarded mid-block writer must enter the pre-write barrier once');
  assert.equal(guardedStats.commit, 1,
    'allowed guarded mid-block writer must commit once');
  assert.equal(guardedStats.redispatch, 1,
    'allowed guarded mid-block writer must early redispatch once');
  assert.equal(guardedStats.storeHelpers, 1,
    'only the guarded code-page write may leave the inline store path');
  assert.equal(view.getBigUint64(Number(FRAME) + OFF_RIP, true), storeNextRip,
    'guarded early exit must publish the exact next RIP');
  assert.equal(view.getBigUint64(Number(FRAME) + OFF_GPR + 3 * 8, true), 0x20n,
    'later flag-clobbering INC must not execute after guarded commit');
  assert.equal(view.getBigUint64(Number(FRAME) + OFF_GPR + 2 * 8, true), 0n,
    'later marker instruction must not execute after guarded commit');
  assert.equal(view.getBigUint64(Number(FRAME) + OFF_GPR + 4 * 8, true), initialStack - 8n,
    'the preceding normal stack write must commit before guarded redispatch');
  assert.deepEqual(Array.from(span(guardedTarget, 8)), Array.from(toBytes(newCode, 8)),
    'guarded code-page write must commit its full byte span atomically');
  for (let offset = 0; offset < 6; ++offset)
    view.setUint8(Number(FRAME) + OFF_FAULT + offset, 0);
  const captureFlags = (bytes, address) => {
    const compiled = compileModeResult(compilerModule, bytes, 'stage2', 1, address);
    const module = new WebAssembly.Module(compiled.block);
    const runtime = makeRuntime(module,
      {storeHelpers: 0, begin: 0, commit: 0, redispatch: 0}, guardState);
    const instance = instantiateMemoryBlock(module, memory, runtime,
      {general: true, hoistFastMem: true});
    view.setBigUint64(Number(FRAME) + OFF_RIP, address, true);
    view.setUint32(Number(FRAME) + OFF_BUDGET, 1, true);
    instance.exports.run(FRAME);
  };
  captureFlags('9c', storeNextRip);
  captureFlags('415a', storeNextRip + 1n);
  assert.equal(view.getBigUint64(Number(FRAME) + OFF_GPR + 10 * 8, true), 0x46n,
    'guarded redispatch must preserve exact CMP RFLAGS before the later INC');

  const committedCode = Array.from(span(guardedTarget, 8))
    .map((byte) => byte.toString(16).padStart(2, '0')).join('');
  const newCodeCompile = compileModeResult(
    compilerModule, committedCode, 'stage2', 1, guardedTarget);
  assert.equal(newCodeCompile.telemetry.decoded, 1,
    'new guarded code bytes must be compiled on the next entry');
  const newCodeModule = new WebAssembly.Module(newCodeCompile.block);
  const newCodeRuntime = makeRuntime(newCodeModule,
    {storeHelpers: 0, begin: 0, commit: 0, redispatch: 0}, guardState);
  const newCodeInstance = instantiateMemoryBlock(newCodeModule, memory, newCodeRuntime,
    {general: true, hoistFastMem: true});
  view.setBigUint64(Number(FRAME) + OFF_RIP, guardedTarget, true);
  view.setUint32(Number(FRAME) + OFF_BUDGET, 1, true);
  newCodeInstance.exports.run(FRAME);
  assert.equal(view.getBigUint64(Number(FRAME) + OFF_GPR, true), 42n,
    'next dispatch must execute the newly committed code bytes');
  assert.equal(view.getBigUint64(Number(FRAME) + OFF_RIP, true), guardedTarget + 5n,
    'new guarded code must publish its exact next RIP');
  console.log('MTRACK_STAGE2_MULTIWRITER_GUARD_EXIT=PASS decoded=5 write_begin=1 write_commit=1 early_redispatch=1 rip=exact flags=0x46 stale_next_insn=0 partial_write=0 new_bytes=executed');
  console.log('MTRACK_STAGE2_FLAG_LIVENESS=PASS pre_dfe_barrier=writer exit_sink_removed_before_ra=1 full_fast_block=1');

  const earlyExitFlagCases = [
    {name: 'ADD CF0', operation: '0501000000', instructions: 1, rax: 0x7fffffffn, rdx: 0n, rbx: 0n, flags: 0x894n},
    {name: 'ADD CF1', operation: '0501000000', instructions: 1, rax: 0xffffffffn, rdx: 0n, rbx: 0n, flags: 0x55n},
    {name: 'SUB CF0', operation: '2d01000000', instructions: 1, rax: 0x80000000n, rdx: 0n, rbx: 0n, flags: 0x814n},
    {name: 'SUB CF1', operation: '2d01000000', instructions: 1, rax: 0n, rdx: 0n, rbx: 0n, flags: 0x95n},
    {name: 'ADC CF0', operation: 'f91500000000', instructions: 2, rax: 0x7fffffffn, rdx: 0n, rbx: 0n, flags: 0x894n},
    {name: 'ADC CF1', operation: 'f91500000000', instructions: 2, rax: 0xffffffffn, rdx: 0n, rbx: 0n, flags: 0x55n},
    {name: 'SBB CF0', operation: 'f91d00000000', instructions: 2, rax: 0x80000000n, rdx: 0n, rbx: 0n, flags: 0x814n},
    {name: 'SBB CF1', operation: 'f91d00000000', instructions: 2, rax: 0n, rdx: 0n, rbx: 0n, flags: 0x95n},
    {name: 'INC CF0', operation: 'f8ffc0', instructions: 2, rax: 0x7fffffffn, rdx: 0n, rbx: 0n, flags: 0x894n},
    {name: 'INC CF1', operation: 'f9ffc0', instructions: 2, rax: 0x7fffffffn, rdx: 0n, rbx: 0n, flags: 0x895n},
    {name: 'DEC CF0', operation: 'f8ffc8', instructions: 2, rax: 0x80000000n, rdx: 0n, rbx: 0n, flags: 0x814n},
    {name: 'DEC CF1', operation: 'f9ffc8', instructions: 2, rax: 0x80000000n, rdx: 0n, rbx: 0n, flags: 0x815n},
    {name: 'CMPXCHG CF0', operation: '0fb1da', instructions: 1, rax: 0x7fffffffn, rdx: 0x7fffffffn, rbx: 0x42n, expectedRdx: 0x42n, flags: 0x44n},
    {name: 'CMPXCHG CF1', operation: '0fb1da', instructions: 1, rax: 0n, rdx: 2n, rbx: 0x42n, expectedRdx: 2n, flags: 0x91n},
  ];
  compileModeResult(compilerModule, 'ba01000000', 'stage2', 1, pc + 0x800n);
  const flagTarget = GUEST_PAGE0 + 0x600n;
  for (const [index, testCase] of earlyExitFlagCases.entries()) {
    const casePC = pc + 0x1000n + BigInt(index * 0x20);
    const flagCapturePC = casePC + 0x18n;
    const code = testCase.operation + '488907ba01000000';
    const instructionCount = testCase.instructions + 2;
    const compiled = compileModeResult(compilerModule, code, 'stage2', instructionCount, casePC);
    console.log(`WAFEX_STAGE2_FLAG_CARRY_TRACE name=${testCase.name} entries=${JSON.stringify(compiled.telemetry.stage2CarryTrace)}`);
    assert.equal(compiled.telemetry.decoded, instructionCount,
      `Stage 2 ${testCase.name}: compilation must retain the flag producer, guarded writer, and marker`);
    if (testCase.name.startsWith('SBB ')) {
      const storeBoundary = Number(casePC) + testCase.operation.length / 2;
      const carryState = compiled.telemetry.stage2CarryTrace.find(
        (entry) => entry.currentRip === storeBoundary,
      );
      assert(carryState, `Stage 2 ${testCase.name}: missing post-SBB store-boundary trace`);
      assert.equal(carryState.markerNormalize, 0,
        `Stage 2 ${testCase.name}: SBB's no-borrow NZCV must not request marker carry inversion`);
      assert.equal(carryState.pendingCarryInvert, 0,
        `Stage 2 ${testCase.name}: committed SBB boundary must retain canonical NZCV carry`);
    }
    const module = new WebAssembly.Module(compiled.block);
    const stats = {storeHelpers: 0, begin: 0, commit: 0, redispatch: 0, reject: 0};
    const guardState = {active: false, codeGuard: false, baseline: null, reject: false};
    const instance = instantiateMemoryBlock(module, memory,
      makeRuntime(module, stats, guardState), {general: true, hoistFastMem: true});
    const flagCapture = compileModeResult(compilerModule, '9c415a', 'stage2', 2, flagCapturePC);
    assert.equal(flagCapture.telemetry.decoded, 2,
      `Stage 2 ${testCase.name}: flag capture must compile PUSHFQ and POP R10`);
    const flagCaptureModule = new WebAssembly.Module(flagCapture.block);
    const captureStats = {storeHelpers: 0, begin: 0, commit: 0, redispatch: 0, reject: 0};
    const captureInstance = instantiateMemoryBlock(flagCaptureModule, memory,
      makeRuntime(flagCaptureModule, captureStats, guardState),
      {general: true, hoistFastMem: true});
    const captureFlags = () => {
      view.setUint32(Number(FRAME) + OFF_BUDGET, 2, true);
      view.setBigUint64(Number(FRAME) + OFF_RIP, flagCapturePC, true);
      captureInstance.exports.run(FRAME);
      return view.getBigUint64(Number(FRAME) + OFF_GPR + 10 * 8, true);
    };
    setPageEntry(view, GUEST_PAGE0, DATA_BASE, 3);
    setPageEntry(view, GUEST_PAGE1, DATA_BASE + 0x1000, 3);

    const initCaseFrame = () => {
      initFrame(FRAME, casePC, flagTarget, 0n, testCase.rax, instructionCount);
      view.setBigUint64(Number(FRAME) + OFF_GPR + 2 * 8, testCase.rdx, true);
      view.setBigUint64(Number(FRAME) + OFF_GPR + 3 * 8, testCase.rbx, true);
    };
    initCaseFrame();
    const initialFlags = captureFlags();
    initCaseFrame();
    instance.exports.run(FRAME);
    assert.equal(view.getBigUint64(Number(FRAME) + OFF_RIP, true), casePC + BigInt(code.length / 2),
      `Stage 2 ${testCase.name}: writable control must complete the full block`);
    assert.equal(view.getUint32(Number(FRAME) + OFF_GPR + 2 * 8, true), 1,
      `Stage 2 ${testCase.name}: writable control must execute its trailing marker`);
    assert.equal(stats.storeHelpers, 0,
      `Stage 2 ${testCase.name}: writable control must keep its store inline`);
    if (testCase.name === 'SBB CF0') {
      const writableFlags = captureFlags();
      console.log(`WAFEX_STAGE2_SBB_CF0_WRITABLE_TRACE rax=0x${view.getBigUint64(Number(FRAME) + OFF_GPR, true).toString(16)} nzcv=0x${view.getUint32(Number(FRAME) + OFF_NZCV, true).toString(16)} captured=0x${writableFlags.toString(16)}`);
    }

    const guardedBaseline = new Uint8Array(memory.buffer, DATA_BASE, 0x2000).slice();
    guardState.active = true;
    guardState.codeGuard = true;
    guardState.baseline = guardedBaseline;
    initCaseFrame();
    if (testCase.name === 'ADD CF0') {
      console.log(`WAFEX_STAGE2_ADD_CF0_PRE_RUN rdx=0x${view.getBigUint64(Number(FRAME) + OFF_GPR + 2 * 8, true).toString(16)} rip=0x${view.getBigUint64(Number(FRAME) + OFF_RIP, true).toString(16)}`);
    }
    setPageEntry(view, GUEST_PAGE0, DATA_BASE, 1);
    assert.equal((view.getBigUint64(slotForPage(GUEST_PAGE0) + ENTRY_PERMS, true) & 2n), 0n,
      `Stage 2 ${testCase.name}: guard transition must revoke the warmed write grant`);
    const exitReason = instance.exports.run(FRAME);
    if (testCase.name === 'ADD CF0') {
      console.log(`WAFEX_STAGE2_ADD_CF0_POST_RUN reason=0x${BigInt(exitReason).toString(16)} rax=0x${view.getBigUint64(Number(FRAME) + OFF_GPR, true).toString(16)} rdx=0x${view.getBigUint64(Number(FRAME) + OFF_GPR + 2 * 8, true).toString(16)} rip=0x${view.getBigUint64(Number(FRAME) + OFF_RIP, true).toString(16)} fault=${view.getUint8(Number(FRAME) + OFF_FAULT)} code=${view.getUint8(Number(FRAME) + OFF_FAULT + 3)} error=0x${view.getUint16(Number(FRAME) + OFF_FAULT + 4, true).toString(16)} begin=${stats.begin} commit=${stats.commit} redispatch=${stats.redispatch}`);
    }
    const writerPC = casePC + BigInt(testCase.operation.length / 2);
    const writerNextPC = writerPC + 3n;
    assert.equal(stats.begin, 1,
      `Stage 2 ${testCase.name}: guarded store must begin exactly once`);
    assert.equal(stats.commit, 1,
      `Stage 2 ${testCase.name}: guarded store must commit exactly once`);
    assert.equal(stats.redispatch, 1,
      `Stage 2 ${testCase.name}: guarded store must redispatch at its committed boundary`);
    assert.equal(view.getBigUint64(Number(FRAME) + OFF_RIP, true), writerNextPC,
      `Stage 2 ${testCase.name}: committed exit must publish the exact next RIP`);
    assert.equal(view.getBigUint64(Number(FRAME) + OFF_GPR + 2 * 8, true),
      testCase.expectedRdx ?? testCase.rdx,
      `Stage 2 ${testCase.name}: trailing marker must not execute after commit`);
    const committedValue = view.getBigUint64(Number(FRAME) + OFF_GPR, true);
    assert.deepEqual(Array.from(span(flagTarget, 8)), Array.from(toBytes(committedValue, 8)),
      `Stage 2 ${testCase.name}: committed bytes must match the architectural source`);
    for (let offset = 0; offset < 6; ++offset)
      view.setUint8(Number(FRAME) + OFF_FAULT + offset, 0);
    guardState.active = false;
    const committedFlags = captureFlags();
    if (testCase.name === 'SBB CF0') {
      console.log(`WAFEX_STAGE2_SBB_CF0_COMMIT_TRACE rax=0x${view.getBigUint64(Number(FRAME) + OFF_GPR, true).toString(16)} nzcv=0x${view.getUint32(Number(FRAME) + OFF_NZCV, true).toString(16)} captured=0x${committedFlags.toString(16)} expected=0x${((initialFlags & ~0x8d5n) | testCase.flags).toString(16)}`);
    }
    assert.equal(committedFlags, (initialFlags & ~0x8d5n) | testCase.flags,
      `Stage 2 ${testCase.name}: committed early exit must preserve exact CF/PF/AF/ZF/SF/OF`);

    span(flagTarget, 8).set(guardedBaseline.subarray(Number(flagTarget - GUEST_PAGE0), Number(flagTarget - GUEST_PAGE0) + 8));
    guardState.active = true;
    guardState.reject = true;
    guardState.baseline = new Uint8Array(memory.buffer, DATA_BASE, 0x2000).slice();
    initCaseFrame();
    instance.exports.run(FRAME);
    assert.equal(stats.begin, 2,
      `Stage 2 ${testCase.name}: rejected store must reach begin exactly once`);
    assert.equal(stats.commit, 1,
      `Stage 2 ${testCase.name}: rejected store must not commit`);
    assert.equal(stats.reject, 1,
      `Stage 2 ${testCase.name}: reject must be recorded exactly once`);
    assert.equal(view.getBigUint64(Number(FRAME) + OFF_RIP, true), writerPC,
      `Stage 2 ${testCase.name}: rejected store must fault at the exact writer RIP`);
    assert.equal(view.getUint8(Number(FRAME) + OFF_FAULT + 1), 14,
      `Stage 2 ${testCase.name}: rejected store must preserve the exact guest signal`);
    assert.equal(view.getUint8(Number(FRAME) + OFF_FAULT + 2), 14,
      `Stage 2 ${testCase.name}: rejected store must preserve the exact fault trap`);
    assert.equal(view.getUint16(Number(FRAME) + OFF_FAULT + 4, true), 2,
      `Stage 2 ${testCase.name}: rejected store must preserve the exact page-fault error bits`);
    assert.equal(view.getBigUint64(Number(FRAME) + OFF_GPR + 2 * 8, true),
      testCase.expectedRdx ?? testCase.rdx,
      `Stage 2 ${testCase.name}: trailing marker must not execute after reject`);
    assert.deepEqual(Array.from(span(flagTarget, 8)),
      Array.from(guardedBaseline.subarray(Number(flagTarget - GUEST_PAGE0), Number(flagTarget - GUEST_PAGE0) + 8)),
      `Stage 2 ${testCase.name}: rejected store must leave all bytes unchanged`);
    for (let offset = 0; offset < 6; ++offset)
      view.setUint8(Number(FRAME) + OFF_FAULT + offset, 0);
    guardState.active = false;
    const rejectedFlags = captureFlags();
    assert.equal(rejectedFlags, (initialFlags & ~0x8d5n) | testCase.flags,
      `Stage 2 ${testCase.name}: rejected early exit must preserve exact CF/PF/AF/ZF/SF/OF`);
  }
  console.log('MTRACK_STAGE2_COMMITTED_FLAG_MATRIX=PASS ops=ADD,SUB,ADC,SBB,INC,DEC,CMPXCHG carry=0,1 commit=exact reject=zero-write flags=CF,PF,AF,ZF,SF,OF rip=exact');
}

function slotForPage(page) {
  return PAGE_CACHE_BASE + Number(
    ((page >> 7n) ^ (page >> 21n)) & BigInt(PAGE_CACHE_MASK));
}

function compileStage3RwxBlock(compilerModule, bytes, compat32, address,
  limit = 2) {
  const compiler = createSnapshotCompiler(compilerModule, {
    dispatch: true,
    memoryProvider: 'external',
    profile: 'general',
    sharedMemory: true,
    hoistFastMem: true,
    inlineTlb: true,
    multiblock: true,
    compat32,
    externalMMMTrackCodegen: true,
    externalMMMTrackStage2: true,
  });
  try {
    return compiler.compile(address, Buffer.from(bytes, 'hex'), limit, 128);
  } finally {
    compiler.close();
  }
}

function runStage3RwxFillExecPatch(compilerModule) {
  const guestPc = GUEST_PAGE0 + 0x100n;
  const patcherPc = GUEST_PAGE0 + 0x200n;
  const target = GUEST_PAGE0 + 0x500n;
  const initialCode = Buffer.from('b81300000090', 'hex'); // mov eax,19; nop
  const patchedCode = Buffer.from('b82a00000090', 'hex'); // mov eax,42; nop
  const patcherCode = 'c747012a000000b863000000'; // patch imm32; stale mov eax,99

  for (const compat32 of [true, false]) {
    const memory = new WebAssembly.Memory({
      address: 'i64', shared: true, initial: 128n, maximum: 128n,
    });
    const view = new DataView(memory.buffer);
    const guestSpan = (address, length) => {
      const relative = BigInt(address) - GUEST_PAGE0;
      assert(relative >= 0n && relative + BigInt(length) <= 0x2000n,
        'Stage 3 RWX lifecycle must stay within the two mapped guest pages');
      return new Uint8Array(memory.buffer, DATA_BASE + Number(relative), length);
    };
    setPageEntry(view, GUEST_PAGE0, DATA_BASE, 3);
    setPageEntry(view, GUEST_PAGE1, DATA_BASE + 0x1000, 3);
    guestSpan(target, initialCode.length).set(initialCode);

    let compileCalls = 0;
    let moduleConstructions = 0;
    let instanceConstructions = 0;
    const compileInstance = (bytes, address, store = null) => {
      ++compileCalls;
      const result = compileStage3RwxBlock(
        compilerModule, bytes, compat32, address, 2);
      assert.equal(result.telemetry.decoded, 2,
        'Stage 3 must compile a two-instruction guarded multiblock');
      assert(WebAssembly.validate(result.block),
        'Stage 3 compiler output must validate before execution');
      ++moduleConstructions;
      const module = new WebAssembly.Module(result.block);
      const runtime = {
        WafexMemoryLoad: () => 0n,
        WafexMemoryStore: store ?? (() => 0n),
        WafexMemoryLoadVector: () => 0n,
        WafexMemoryStoreVector: () => 0n,
      };
      for (const {name, kind} of WebAssembly.Module.imports(module)) {
        if (kind === 'function' && !Object.hasOwn(runtime, name))
          runtime[name] = () => 0n;
      }
      ++instanceConstructions;
      return instantiateMemoryBlock(module, memory, runtime, {
        general: true, hoistFastMem: true,
      });
    };
    const initFrame = (address, budget = 2) => {
      const base = Number(FRAME);
      view.setBigUint64(base + OFF_RIP, address, true);
      view.setBigUint64(base + OFF_PCACHE, BigInt(PAGE_CACHE_BASE), true);
      view.setBigUint64(base + OFF_EPOCH, (1n << 32n) | 1n, true);
      view.setUint32(base + OFF_BUDGET, budget, true);
      for (let offset = 0; offset < 6; ++offset)
        view.setUint8(base + OFF_FAULT + offset, 0);
      for (let index = 0; index < 16; ++index)
        view.setBigUint64(base + OFF_GPR + index * 8, 0n, true);
    };
    const runTarget = (instance, expectedEax) => {
      initFrame(guestPc);
      instance.exports.run(FRAME);
      assert.equal(view.getUint8(Number(FRAME) + OFF_FAULT), 0,
        'Stage 3 target execution must complete without a guest fault');
      assert.equal(view.getBigUint64(Number(FRAME) + OFF_RIP, true),
        guestPc + 6n, 'Stage 3 target must preserve exact next RIP');
      assert.equal(view.getUint32(Number(FRAME) + OFF_GPR, true), expectedEax,
        'Stage 3 target must execute the current code bytes');
    };

    const initialInstance = compileInstance(initialCode.toString('hex'), guestPc);
    for (let i = 0; i < 200; ++i) runTarget(initialInstance, 19);
    assert.equal(compileCalls, 1,
      'the initial RWX code must compile once across 200 actual invocations');

    let guardActive = false;
    let guardedPageFlags = 0;
    let beginCalls = 0;
    let commitCalls = 0;
    let guardedBaseline = null;
    const store = (address, value, state, width) => {
      const length = Number(width);
      if (!guardActive) {
        guestSpan(address, length).set(toBytes(value, length));
        return 0n;
      }
      assert.equal(BigInt(address) & ~0xfffn, GUEST_PAGE0,
        'guard callback must identify the guarded JIT page');
      const offset = Number(BigInt(address) - target);
      assert(guardedBaseline && offset >= 0 &&
        offset + length <= guardedBaseline.length,
      'guard callback must validate the complete write span against its baseline');
      assert.deepEqual(Array.from(guestSpan(address, length)),
        Array.from(guardedBaseline.subarray(offset, offset + length)),
      'guard begin must run before the first byte changes');
      ++beginCalls;
      assert((guardedPageFlags & PAGE_FLAG_CODE_GUARD) !== 0,
        'guarded callback must be authorized only for CODE_GUARD');
      guestSpan(address, length).set(toBytes(value, length));
      ++commitCalls;
      const base = Number(state);
      view.setUint8(base + OFF_FAULT, 1);
      view.setUint8(base + OFF_FAULT + 1, 0);
      view.setUint8(base + OFF_FAULT + 2, 0);
      view.setUint8(base + OFF_FAULT + 3, 0x53);
      view.setUint16(base + OFF_FAULT + 4, 0x5802, true);
      return 0n;
    };
    const patcher = compileInstance(patcherCode, patcherPc, store);

    // Warm the page's writable fast grant, then restore the initial bytes and
    // revoke that grant with a real setPageEntry transition before the patch.
    initFrame(patcherPc);
    view.setBigUint64(Number(FRAME) + OFF_GPR + 7 * 8, target, true);
    patcher.exports.run(FRAME);
    assert.equal(view.getUint32(Number(FRAME) + OFF_GPR, true), 99,
      'writable warm writer must finish the following instruction');
    assert.equal(beginCalls, 0,
      'writable warm writer must use its existing fast grant');
    guestSpan(target, initialCode.length).set(initialCode);
    setPageEntry(view, GUEST_PAGE0, DATA_BASE, 1);
    assert.equal(view.getBigUint64(slotForPage(GUEST_PAGE0) + ENTRY_PERMS, true) & 2n,
      0n, 'RO_CODE_GUARD transition must revoke the warmed write grant');

    guardedBaseline = guestSpan(target, initialCode.length).slice();
    guardedPageFlags = PAGE_FLAG_CODE_GUARD;
    guardActive = true;
    initFrame(patcherPc);
    view.setBigUint64(Number(FRAME) + OFF_GPR + 7 * 8, target, true);
    const flagsBefore = new Uint8Array(
      memory.buffer, Number(FRAME) + 1008, 48).slice();
    patcher.exports.run(FRAME);
    assert.equal(beginCalls, 1, 'guarded patch must enter begin exactly once');
    assert.equal(commitCalls, 1, 'guarded patch must commit exactly once');
    assert.equal(view.getBigUint64(Number(FRAME) + OFF_RIP, true),
      patcherPc + 7n, 'guarded patch must resume at the precise next RIP');
    assert.equal(view.getUint32(Number(FRAME) + OFF_GPR, true), 0,
      'stale post-store instruction must not execute');
    assert.deepEqual(Array.from(new Uint8Array(
      memory.buffer, Number(FRAME) + 1008, 48)), Array.from(flagsBefore),
    'guarded patch early exit must preserve the exact guest flags');
    assert.deepEqual(Array.from(guestSpan(target, patchedCode.length)),
      Array.from(patchedCode), 'guarded patch must update the exact code bytes');

    const patchedInstance = compileInstance(patchedCode.toString('hex'), guestPc);
    for (let i = 0; i < 200; ++i) runTarget(patchedInstance, 42);
    assert.equal(compileCalls, 3,
      'patcher plus initial and patched target are the only three compiles');
    assert.equal(moduleConstructions, 3,
      'one module is constructed per distinct compiled block');
    assert.equal(instanceConstructions, 3,
      'one instance is retained per distinct compiled block');
  }
  console.log('MTRACK_STAGE3_PHP_RWX_FILL_EXEC_PATCH=PASS widths=w32,w64 initial_compile=1 patcher=1 patch_compile=1 invocations=200+200 begin_commit=1/1 stale_next_insn=0 exact_rip_flags=1');
}

export async function runMTrackHotPageChecks(compilerModule) {
  const scalarCases = [
    ...[
      ['scalar byte store', '8807', 'SCALAR_1B', 1, GUEST_PAGE0 + 0x111n],
      ['scalar unaligned word store', '668907', 'SCALAR_2B_UNALIGNED', 2, GUEST_PAGE0 + 0x123n],
      ['scalar dword store', '8907', 'SCALAR_4B', 4, GUEST_PAGE0 + 0x134n],
    ].map(([name, bytes, marker, width, address]) => ({
      name, marker, bytes, access: 'scalar', address,
      expectedBeginLength: width,
      setInputs(view, phase) {
        const value = phase === 'warm' ? 0x2122232425262728n : 0x9192939495969798n;
        view.setBigUint64(Number(FRAME) + OFF_GPR, value, true);
        return toBytes(value, width);
      },
    })),
    {
      name: 'scalar hot page', marker: 'SCALAR', bytes: '488937', access: 'scalar',
      address: GUEST_PAGE0 + 0x123n,
      setInputs(view, phase) {
        const value = phase === 'warm' ? 0x1112131415161718n : 0x8182838485868788n;
        view.setBigUint64(Number(FRAME) + OFF_GPR + 6 * 8, value, true);
        return toBytes(value, 8);
      },
    },
    {
      name: 'scalar cross-page span', marker: 'SCALAR_CROSS_PAGE', bytes: '488937', access: 'scalar',
      address: GUEST_PAGE0 + 0xffcn, crossPage: true,
      setInputs(view, phase) {
        const value = phase === 'warm' ? 0x2122232425262728n : 0x9192939495969798n;
        view.setBigUint64(Number(FRAME) + OFF_GPR + 6 * 8, value, true);
        return toBytes(value, 8);
      },
    },
    {
      name: 'ENTER stack push', marker: 'STACK_ENTER_PUSH',
      bytes: 'c8100001', access: 'scalar', address: GUEST_PAGE0 + 0x900n,
      guardedAllow: 'transient', skipGuardPayloadCheck: true,
      expectedWriteLength: 16, expectedBeginLength: 8,
      setInputs(view, phase) {
        const stackTop = this.address + 16n;
        const oldFrame = phase === 'warm' ? 0x1122334455667788n : 0x8877665544332211n;
        view.setBigUint64(Number(FRAME) + OFF_GPR + 4 * 8, stackTop, true);
        view.setBigUint64(Number(FRAME) + OFF_GPR + 5 * 8, oldFrame, true);
        return new Uint8Array([
          ...toBytes(stackTop - 8n, 8), ...toBytes(oldFrame, 8),
        ]);
      },
    },
    {
      name: 'ENTER level-zero single stack push', marker: 'STACK_ENTER_SINGLE_PUSH',
      bytes: 'c8100000', access: 'scalar', address: GUEST_PAGE0 + 0x920n,
      expectedBeginLength: 8,
      setInputs(view, phase) {
        const oldFrame = phase === 'warm' ? 0x1122334455667788n : 0x8877665544332211n;
        view.setBigUint64(Number(FRAME) + OFF_GPR + 4 * 8, this.address + 8n, true);
        view.setBigUint64(Number(FRAME) + OFF_GPR + 5 * 8, oldFrame, true);
        return toBytes(oldFrame, 8);
      },
    },
    {
      name: 'FXSAVE same-page 416-byte emitted span', marker: 'FXSAVE_416B_SPAN',
      bytes: '480fae07', access: 'memop', address: GUEST_PAGE0 + 0x200n,
      guardedAllow: 'transient', expectedBeginLength: 416,
      skipWarmPayloadCheck: true, skipGuardPayloadCheck: true,
      expectedWriteLength: 416,
      warmCheckLength: 512,
      setInputs(view, phase) {
        const xmm = new Uint8Array(view.buffer, Number(FRAME) + OFF_XMM, 16);
        xmm.set(new Uint8Array(16).fill(phase === 'warm' ? 0x5a : 0xa5));
        return new Uint8Array(512);
      },
    },
    {
      name: 'unaligned AVX 32-byte store span', marker: 'VECTOR_32B_SPAN',
      bytes: 'c5fe7f07', access: 'memop', address: GUEST_PAGE0 + 0x203n,
      guardedAllow: 'transient', expectedAccess: 'memop', expectedBeginLength: 32,
      skipWarmPayloadCheck: true, skipGuardPayloadCheck: true,
      expectedWriteLength: 32, warmCheckLength: 32,
      setInputs(view, phase) {
        new Uint8Array(view.buffer, Number(FRAME) + OFF_XMM, 16)
          .fill(phase === 'warm' ? 0x4c : 0x8d);
        return new Uint8Array(32);
      },
    },
  ];
  const vectorCases = [
    {
      name: 'unaligned vector 16-byte hot page', marker: 'VECTOR_16B_UNALIGNED', bytes: '0f1107', access: 'vector',
      address: GUEST_PAGE0 + 0x183n,
      setInputs(view, phase) {
        const payload = new Uint8Array(16).fill(phase === 'warm' ? 0x31 : 0x72);
        new Uint8Array(view.buffer, Number(FRAME) + OFF_XMM, 16).set(payload);
        return payload;
      },
    },
    {
      name: 'vector 16-byte cross-page span', marker: 'VECTOR_16B_CROSS_PAGE', bytes: '0f1107', access: 'vector',
      address: GUEST_PAGE0 + 0xff8n, crossPage: true,
      setInputs(view, phase) {
        const payload = new Uint8Array(16).fill(phase === 'warm' ? 0x43 : 0x84);
        new Uint8Array(view.buffer, Number(FRAME) + OFF_XMM, 16).set(payload);
        return payload;
      },
    },
  ];
  const narrowVectorCases = [
    ['unaligned narrow vector dword store', '660f7e07', 'VECTOR_4B_UNALIGNED', 4],
    ['unaligned narrow vector qword store', '660fd607', 'VECTOR_8B_UNALIGNED', 8],
  ].map(([name, bytes, marker, width]) => ({
    name, marker, bytes, access: 'scalar', address: GUEST_PAGE0 + BigInt(0x281 + width),
    expectedBeginLength: width,
    setInputs(view, phase) {
      const payload = new Uint8Array(16).fill(phase === 'warm' ? 0x36 : 0x79);
      new Uint8Array(view.buffer, Number(FRAME) + OFF_XMM, 16).set(payload);
      return payload.subarray(0, width);
    },
  }));
  const maskedVectorCases = [
    {
      name: 'MASKMOVDQU same-page active-lane span', marker: 'MASKMOVDQU_SPAN',
      bytes: '660ff7c1', access: 'vector', address: GUEST_PAGE0 + 0x500n,
      expectedBeginLength: 16,
    },
    {
      name: 'MASKMOVDQU cross-page active-lane span', marker: 'MASKMOVDQU_CROSS_PAGE',
      bytes: '660ff7c1', access: 'vector', address: GUEST_PAGE0 + 0xff8n,
      crossPage: true, expectedBeginLength: 16,
    },
  ].map((testCase) => ({
    ...testCase,
    setInputs(view, phase) {
      const data = new Uint8Array(16).map((_, index) =>
        (phase === 'warm' ? 0x30 : 0x80) + index);
      const mask = new Uint8Array(16).fill(0x80);
      new Uint8Array(view.buffer, Number(FRAME) + OFF_XMM, 16).set(data);
      new Uint8Array(view.buffer, Number(FRAME) + OFF_XMM + 16, 16).set(mask);
      return data;
    },
  }));
  const atomicCases = [
    ['atomic LOCK CMPXCHG', 'f0480fb10f', 'ATOMIC_CMPXCHG', true],
    ['atomic LOCK XADD', 'f0480fc10f', 'ATOMIC_XADD', false],
  ].map(([name, bytes, marker, isCompareExchange]) => ({
    name, marker, bytes, access: 'atomic', address: GUEST_PAGE0 + 0x200n,
    setInputs(view, phase) {
      const value = phase === 'warm' ? 0x35363738393a3b3cn : 0x95969798999a9b9cn;
      view.setBigUint64(Number(FRAME) + OFF_GPR + 1 * 8, value, true);
      const expected = isCompareExchange && !this.reject && phase === 'guarded'
        ? 0x35363738393a3b3cn : 0n;
      view.setBigUint64(Number(FRAME) + OFF_GPR + 0 * 8, expected, true);
      return toBytes(value, 8);
    },
  }));
  const memopCases = [
    {
      name: 'REP STOSB coalesced scalar span', marker: 'MEMOP_REP_STOS', bytes: 'f3aa',
      access: 'memop', expectedAccess: 'scalar', address: GUEST_PAGE0 + 0x300n,
      setInputs(view, phase) {
        const value = phase === 'warm' ? 0x5a : 0xa5;
        const payload = new Uint8Array([value]);
        view.setBigUint64(Number(FRAME) + OFF_GPR + 0 * 8, BigInt(value), true);
        view.setBigUint64(Number(FRAME) + OFF_GPR + 1 * 8, 1n, true);
        return payload;
      },
    },
    {
      name: 'REP MOVSB guarded copy span', marker: 'MEMOP_REP_MOVS', bytes: 'f3a4',
      access: 'memop', expectedAccess: 'scalar', address: GUEST_PAGE0 + 0x400n,
      setInputs(view, phase) {
        const source = GUEST_PAGE1 + 0x400n;
        const payload = new Uint8Array([phase === 'warm' ? 0x67 : 0xb8]);
        new Uint8Array(view.buffer,
          DATA_BASE + Number(source - GUEST_PAGE0), payload.length).set(payload);
        view.setBigUint64(Number(FRAME) + OFF_GPR + 6 * 8, source, true);
        view.setBigUint64(Number(FRAME) + OFF_GPR + 1 * 8, 1n, true);
        return payload;
      },
    },
    {
      name: 'REP STOSB eight-byte bulk span', marker: 'MEMOP_REP_STOS_BULK',
      bytes: 'f3aa', access: 'memop', address: GUEST_PAGE0 + 0x600n,
      guardedAllow: 'transient', expectedBeginLength: 8,
      setInputs(view, phase) {
        const value = phase === 'warm' ? 0x5a : 0xa5;
        const payload = new Uint8Array(8).fill(value);
        view.setBigUint64(Number(FRAME) + OFF_GPR + 0 * 8, BigInt(value), true);
        view.setBigUint64(Number(FRAME) + OFF_GPR + 1 * 8, 8n, true);
        return payload;
      },
    },
    {
      name: 'REP MOVSB eight-byte bulk copy span', marker: 'MEMOP_REP_MOVS_BULK',
      bytes: 'f3a4', access: 'memop', address: GUEST_PAGE0 + 0x700n,
      guardedAllow: 'transient', expectedBeginLength: 8,
      setInputs(view, phase) {
        const source = GUEST_PAGE1 + 0x700n;
        const payload = new Uint8Array(8).fill(phase === 'warm' ? 0x67 : 0xb8);
        new Uint8Array(view.buffer,
          DATA_BASE + Number(source - GUEST_PAGE0), payload.length).set(payload);
        view.setBigUint64(Number(FRAME) + OFF_GPR + 6 * 8, source, true);
        view.setBigUint64(Number(FRAME) + OFF_GPR + 1 * 8, 8n, true);
        return payload;
      },
    },
  ];

  const matrixCases = [
    ...scalarCases, ...vectorCases, ...narrowVectorCases, ...maskedVectorCases,
    ...atomicCases, ...memopCases,
  ].flatMap((testCase) => {
    const rejected = {
      ...testCase,
      name: `${testCase.name} reject`,
      marker: `${testCase.marker}_REJECT`,
      reject: true,
      guardMode: 'reject',
    };
    const guardMode = testCase.guardedAllow ?? (testCase.crossPage ? 'transient' : 'retry');
    const allowed = {
      ...testCase,
      name: `${testCase.name} allowed`,
      marker: `${testCase.marker}_${guardMode === 'retry' ? 'COMMIT' : 'TRANSIENT'}`,
      reject: false,
      guardMode,
    };
    return [rejected, allowed];
  });

  for (const testCase of matrixCases) {
    runHotPageCase(compilerModule, testCase);
  }

  for (const mode of ['off', 'stage1', 'stage2']) {
    for (const width of [8, 16, 32, 64]) {
      runXaddWidthCase(compilerModule, width, mode);
      runXaddWidthCase(compilerModule, width, mode, true);
    }
  }
  runStage2CrossPageStore(compilerModule, false);
  runStage2CrossPageStore(compilerModule, true);
  runStage2MultiWriterFastPath(compilerModule);
  runStage3RwxFillExecPatch(compilerModule);

  const defaultBytes = compile(compilerModule, '488937', undefined);
  const offBytes = compile(compilerModule, '488937', false);
  assert.deepEqual(defaultBytes, offBytes,
    'default-off MTrack output must remain byte-identical to explicit OFF');

  const memory = new WebAssembly.Memory({
    address: 'i64', shared: true, initial: 128n, maximum: 128n,
  });
  const view = new DataView(memory.buffer);
  setPageEntry(view, GUEST_PAGE0, DATA_BASE, 3);
  setPageEntry(view, GUEST_PAGE1, DATA_BASE + 0x1000, 3);
  const value = 0xabcdef0123456789n;
  const fallbackStore = (address, storedValue, _state, width) => {
    const relative = BigInt(address) - GUEST_PAGE0;
    new Uint8Array(memory.buffer, DATA_BASE + Number(relative), Number(width))
      .set(toBytes(storedValue, Number(width)));
  };
  const vector = buildVectorBridge(memory, () => new Uint8Array(16), () => {});
  const module = new WebAssembly.Module(defaultBytes);
  const runtime = {
    WafexMemoryLoad: () => 0n,
    WafexMemoryStore: fallbackStore,
    WafexMemoryLoadVector: vector.load_vec,
    WafexMemoryStoreVector: vector.store_vec,
  };
  for (const {name, kind} of WebAssembly.Module.imports(module)) {
    if (kind === 'function' && !Object.hasOwn(runtime, name)) runtime[name] = () => 0n;
  }
  const instance = instantiateMemoryBlock(module, memory, runtime, {
    general: true, hoistFastMem: true,
  });
  view.setBigUint64(Number(FRAME) + OFF_RIP, 0x401000n, true);
  view.setBigUint64(Number(FRAME) + OFF_PCACHE, BigInt(PAGE_CACHE_BASE), true);
  view.setBigUint64(Number(FRAME) + OFF_EPOCH, (1n << 32n) | 1n, true);
  view.setBigUint64(Number(FRAME) + OFF_GPR + 7 * 8, GUEST_PAGE0 + 0x500n, true);
  view.setBigUint64(Number(FRAME) + OFF_GPR + 6 * 8, value, true);
  view.setUint32(Number(FRAME) + OFF_BUDGET, 1, true);
  instance.exports.run(FRAME);
  assert.deepEqual(
    Array.from(new Uint8Array(memory.buffer, DATA_BASE + 0x500, 8)),
    Array.from(toBytes(value, 8)),
    'default-off generated code must keep its ordinary writable store behavior',
  );
  console.log('MTRACK_DEFAULT_OFF_BYTE_IDENTICAL=PASS flag=0 output-identical=1 writable-store=1');
}
