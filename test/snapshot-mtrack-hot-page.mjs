// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {instantiateMemoryBlock} from '../runtime/snapshot-block.mjs';

const FRAME = 0x40000n;
const OFF_RIP = 24;
const OFF_GPR = 32;
const OFF_XMM = 448;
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
