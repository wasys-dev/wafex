#!/usr/bin/env node
// SPDX-License-Identifier: MIT
// Live snapshot-compiler regression for addr32 REP pointer wrapping. The
// external guest resolver backs three 4 KiB virtual pages with separate JS
// arrays, so no 4 GiB linear memory is needed.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {instantiateMemoryBlock} from '../runtime/snapshot-block.mjs';

const PAGE_SIZE = 4096n;
const PAGE_MASK = PAGE_SIZE - 1n;
const PAGE_HIGH32 = 0xfffff000n;
const PAGE_ZERO = 0n;
const PAGE_HIGH64 = 0x100000000n;
const FRAME = 0x40000n;
const FRAME_RIP = 24;
const FRAME_GPRS = 32;
const FRAME_FAULT = 1808;
const RCX = 1;
const RSI = 6;
const RDI = 7;
const MEMORY_PAGES = 128;

const inputPath = process.argv[2];
if (!inputPath) {
  console.error('usage: node test/snapshot-addr32-rep-wrap.mjs /path/to/compiler.wasm');
  process.exit(2);
}

function makePages() {
  const pages = new Map([
    [PAGE_HIGH32, new Uint8Array(Number(PAGE_SIZE)).fill(0xa1)],
    [PAGE_ZERO, new Uint8Array(Number(PAGE_SIZE)).fill(0xb2)],
    [PAGE_HIGH64, new Uint8Array(Number(PAGE_SIZE)).fill(0xc3)],
  ]);
  const high32 = pages.get(PAGE_HIGH32);
  const zero = pages.get(PAGE_ZERO);
  const high64 = pages.get(PAGE_HIGH64);
  high32[0xffe] = 0x11;
  high32[0xfff] = 0x12;
  for (let i = 0; i < 6; i++) {
    zero[i] = 0x21 + i;
    high64[i] = 0x31 + i;
  }
  return pages;
}

function makeGuestResolver(pages, trace, frame) {
  function locate(address) {
    const va = BigInt(address);
    const pageBase = va & ~PAGE_MASK;
    const page = pages.get(pageBase);
    if (!page) throw new Error(`external guest resolver missed 0x${va.toString(16)}`);
    trace.touchedPages.add(pageBase);
    return {page, offset: Number(va & PAGE_MASK)};
  }

  function readValue(address, width) {
    let value = 0n;
    for (let i = 0; i < width; i++) {
      const {page, offset} = locate(BigInt(address) + BigInt(i));
      value |= BigInt(page[offset]) << BigInt(i * 8);
    }
    return value;
  }

  function writeValue(address, value, width) {
    let bits = BigInt(value);
    for (let i = 0; i < width; i++) {
      const {page, offset} = locate(BigInt(address) + BigInt(i));
      page[offset] = Number(bits & 0xffn);
      bits >>= 8n;
    }
  }

  function directionAndWidth(encodedWidth) {
    const encoded = Number(encodedWidth) >>> 0;
    const width = encoded & 0x7fffffff;
    assert([1, 2, 4, 8].includes(width), `unexpected REP element width ${encoded}`);
    return {width, backwards: (encoded & 0x80000000) !== 0};
  }

  function checkFrame(frameArg) {
    assert.equal(BigInt(frameArg), frame, 'memory helper received the wrong CpuStateFrame');
  }

  return {
    WafexMemoryLoad(address, frameArg, width) {
      checkFrame(frameArg);
      trace.scalarLoads++;
      return readValue(address, Number(width));
    },
    WafexMemoryStore(address, value, frameArg, width) {
      checkFrame(frameArg);
      trace.scalarStores++;
      writeValue(address, value, Number(width));
    },
    WafexMemoryBulkCopy(dst, src, count, encodedWidth, frameArg) {
      checkFrame(frameArg);
      const {width, backwards} = directionAndWidth(encodedWidth);
      const n = BigInt(count);
      trace.bulkCopies.push({dst: BigInt(dst), src: BigInt(src), count: n, width, backwards});
      for (let i = 0n; i < n; i++) {
        const step = BigInt(width) * i * (backwards ? -1n : 1n);
        const value = readValue(BigInt(src) + step, width);
        writeValue(BigInt(dst) + step, value, width);
      }
      return 0n;
    },
    WafexMemoryBulkSet(dst, value, count, encodedWidth, frameArg) {
      checkFrame(frameArg);
      const {width, backwards} = directionAndWidth(encodedWidth);
      const n = BigInt(count);
      trace.bulkSets.push({dst: BigInt(dst), count: n, width, backwards});
      for (let i = 0n; i < n; i++) {
        const step = BigInt(width) * i * (backwards ? -1n : 1n);
        writeValue(BigInt(dst) + step, value, width);
      }
      return 0n;
    },
  };
}

function setRegister(view, index, value) {
  view.setBigUint64(Number(FRAME) + FRAME_GPRS + index * 8, BigInt(value), true);
}

function getRegister(view, index) {
  return view.getBigUint64(Number(FRAME) + FRAME_GPRS + index * 8, true);
}

function compileBlock(compiler, pc, hex) {
  const input = Buffer.from(hex, 'hex');
  const result = compiler.compile(pc, input, 1, MEMORY_PAGES, {
    mem32Table32: true,
    inlineTlb: false,
  });
  assert(result.block instanceof Uint8Array, `compile at 0x${pc.toString(16)} did not return a block`);
  assert.equal(result.telemetry.decoded, 1, 'fixture must compile exactly one REP instruction');
  assert(WebAssembly.validate(result.block), 'compiler returned invalid guest block Wasm');
  return result;
}

function runCase(compiler, pc, hex, registers) {
  const compiled = compileBlock(compiler, pc, hex);
  const pages = makePages();
  const trace = {touchedPages: new Set(), scalarLoads: 0, scalarStores: 0, bulkCopies: [], bulkSets: []};
  const memory = new WebAssembly.Memory({initial: MEMORY_PAGES, maximum: MEMORY_PAGES});
  const view = new DataView(memory.buffer);
  view.setBigUint64(Number(FRAME) + FRAME_RIP, pc, true);
  view.setUint8(Number(FRAME) + FRAME_FAULT, 0);
  view.setUint32(Number(FRAME) + 4112, 1024, true); // SnapshotBudget
  for (let reg = 0; reg < 16; reg++) setRegister(view, reg, 0n);
  for (const [reg, value] of Object.entries(registers)) setRegister(view, Number(reg), value);

  const wasm = new WebAssembly.Module(compiled.block);
  const functionImports = WebAssembly.Module.imports(wasm)
    .filter(({kind}) => kind === 'function').map(({name}) => name);
  const expectedImports = new Set([
    'WafexMemoryLoad', 'ml',
    'WafexMemoryStore', 'ms',
    'WafexMemoryBulkCopy', 'bc',
    'WafexMemoryBulkSet', 'bs',
  ]);
  const unexpected = functionImports.filter(name => !expectedImports.has(name));
  assert.deepEqual(unexpected, [], `unexpected runtime imports: ${unexpected.join(', ')}`);
  const instance = instantiateMemoryBlock(wasm, memory, makeGuestResolver(pages, trace, FRAME), {
    general: true,
    mem32Table32: true,
  });
  assert.equal(instance.exports.run(FRAME), 0n, 'REP block must complete normally');
  assert.equal(view.getUint8(Number(FRAME) + FRAME_FAULT), 0, 'REP helper reported a guest fault');

  return {
    compiled,
    pages,
    trace,
    view,
    rcx: getRegister(view, RCX),
    rsi: getRegister(view, RSI),
    rdi: getRegister(view, RDI),
  };
}

function pageBytes(pages, pageBase, offset, count) {
  return [...pages.get(pageBase).subarray(offset, offset + count)];
}

function touched(trace) {
  return [...trace.touchedPages].sort((a, b) => a < b ? -1 : a > b ? 1 : 0);
}

function expectPages(trace, expected, label) {
  assert.deepEqual(touched(trace), expected, `${label}: external resolver page set`);
}

function verifyMovsAddr32(result) {
  assert.equal(result.rcx, 0n, 'addr32 MOVSB must consume RCX');
  assert.equal(result.rsi, 6n, 'addr32 MOVSB must wrap and zero-extend RSI');
  assert.equal(result.rdi, 5n, 'addr32 MOVSB must wrap and zero-extend RDI');
  assert.deepEqual(pageBytes(result.pages, PAGE_HIGH32, 0xffd, 3), [0x11, 0x12, 0x21]);
  assert.deepEqual(pageBytes(result.pages, PAGE_ZERO, 0, 5), [0x22, 0x23, 0x24, 0x25, 0x26]);
  assert.deepEqual(pageBytes(result.pages, PAGE_HIGH64, 0, 6), [0x31, 0x32, 0x33, 0x34, 0x35, 0x36]);
  expectPages(result.trace, [PAGE_ZERO, PAGE_HIGH32], 'addr32 MOVSB');
  assert.equal(result.trace.bulkCopies.length, 0, 'wrapping MOVSB must use the per-element loop');
}

function verifyMovsLong(result) {
  assert.equal(result.rcx, 0n, 'long-mode MOVSB must consume RCX');
  assert.equal(result.rsi, 0x100000006n, 'long-mode MOVSB must keep 64-bit RSI');
  assert.equal(result.rdi, 0x100000005n, 'long-mode MOVSB must keep 64-bit RDI');
  assert.equal(result.trace.bulkCopies.length, 1, 'long-mode MOVSB should use one bulk-copy call');
  assert.equal(result.trace.bulkCopies[0].count, 8n, 'long-mode MOVSB must not cap at the 4 GiB boundary');
  assert.deepEqual(pageBytes(result.pages, PAGE_HIGH32, 0xffd, 3), [0x11, 0x12, 0x31]);
  assert.deepEqual(pageBytes(result.pages, PAGE_ZERO, 0, 6), [0x21, 0x22, 0x23, 0x24, 0x25, 0x26]);
  assert.deepEqual(pageBytes(result.pages, PAGE_HIGH64, 0, 5), [0x32, 0x33, 0x34, 0x35, 0x36]);
  expectPages(result.trace, [PAGE_HIGH32, PAGE_HIGH64], 'long-mode MOVSB');
}

function verifyStosAddr32(result) {
  assert.equal(result.rcx, 0n, 'addr32 STOSB must consume RCX');
  assert.equal(result.rdi, 5n, 'addr32 STOSB must wrap and zero-extend RDI');
  assert.deepEqual(pageBytes(result.pages, PAGE_HIGH32, 0xffd, 3), [0x5a, 0x5a, 0x5a]);
  assert.deepEqual(pageBytes(result.pages, PAGE_ZERO, 0, 5), [0x5a, 0x5a, 0x5a, 0x5a, 0x5a]);
  assert.deepEqual(pageBytes(result.pages, PAGE_HIGH64, 0, 6), [0x31, 0x32, 0x33, 0x34, 0x35, 0x36]);
  expectPages(result.trace, [PAGE_ZERO, PAGE_HIGH32], 'addr32 STOSB');
  assert.equal(result.trace.bulkSets.length, 0, 'wrapping STOSB must use the per-element loop');
}

function verifyStosLong(result) {
  assert.equal(result.rcx, 0n, 'long-mode STOSB must consume RCX');
  assert.equal(result.rdi, 0x100000005n, 'long-mode STOSB must keep 64-bit RDI');
  assert.equal(result.trace.bulkSets.length, 1, 'long-mode STOSB should use one bulk-set call');
  assert.equal(result.trace.bulkSets[0].count, 8n, 'long-mode STOSB must not cap at the 4 GiB boundary');
  assert.deepEqual(pageBytes(result.pages, PAGE_HIGH32, 0xffd, 3), [0x5a, 0x5a, 0x5a]);
  assert.deepEqual(pageBytes(result.pages, PAGE_ZERO, 0, 6), [0x21, 0x22, 0x23, 0x24, 0x25, 0x26]);
  assert.deepEqual(pageBytes(result.pages, PAGE_HIGH64, 0, 5), [0x5a, 0x5a, 0x5a, 0x5a, 0x5a]);
  expectPages(result.trace, [PAGE_HIGH32, PAGE_HIGH64], 'long-mode STOSB');
}

function main() {
  const compilerModule = new WebAssembly.Module(readFileSync(inputPath));
  const compiler = createSnapshotCompiler(compilerModule, {
    dispatch: true,
    memoryProvider: 'external',
    externalProfile: 'general',
    mem32Table32: true,
  });
  try {
    const count = 8n;
    const addr32Rsi = 0x12345678fffffffen;
    const addr32Rdi = 0x87654321fffffffdn;
    const addr32StosRdi = 0x87654321fffffffdn;
    const cases = [
      {
        name: 'addr32-rep-movsb-wraps-at-4g',
        result: runCase(compiler, 0x401000n, '67f3a4', {
          [RCX]: count, [RSI]: addr32Rsi, [RDI]: addr32Rdi,
        }),
        verify: verifyMovsAddr32,
      },
      {
        name: 'long-rep-movsb-crosses-4g-without-wrap',
        result: runCase(compiler, 0x401010n, 'f3a4', {
          [RCX]: count, [RSI]: 0xfffffffen, [RDI]: 0xfffffffDn,
        }),
        verify: verifyMovsLong,
      },
      {
        name: 'addr32-rep-stosb-wraps-at-4g',
        result: runCase(compiler, 0x401020n, '67f3aa', {
          [0]: 0x5an, [RCX]: count, [RDI]: addr32StosRdi,
        }),
        verify: verifyStosAddr32,
      },
      {
        name: 'long-rep-stosb-crosses-4g-without-wrap',
        result: runCase(compiler, 0x401030n, 'f3aa', {
          [0]: 0x5an, [RCX]: count, [RDI]: 0xfffffffDn,
        }),
        verify: verifyStosLong,
      },
    ];
    for (const c of cases) c.verify(c.result);
    console.log(JSON.stringify({
      compiler: inputPath,
      guestPageBases: ['0xfffff000', '0x0', '0x100000000'],
      physicalBackingPages: 3,
      cases: cases.map(({name, result}) => ({
        name,
        decoded: result.compiled.telemetry.decoded,
        rcx: `0x${result.rcx.toString(16)}`,
        rsi: `0x${result.rsi.toString(16)}`,
        rdi: `0x${result.rdi.toString(16)}`,
        bulkCopyCalls: result.trace.bulkCopies.length,
        bulkSetCalls: result.trace.bulkSets.length,
        scalarLoads: result.trace.scalarLoads,
        scalarStores: result.trace.scalarStores,
        touchedPages: touched(result.trace).map(page => `0x${page.toString(16)}`),
      })),
      passed: true,
    }));
  } finally {
    compiler.close();
  }
}

main();
