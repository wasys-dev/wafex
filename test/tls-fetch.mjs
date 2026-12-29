// SPDX-License-Identifier: MIT
// CI: node test/tls-fetch.mjs path/to/reuse-compiler.wasm
// Reuse one compiled block with different live FS/GS bases. Exercise both
// the inline TLB and a page-spanning slow read, including permission faults.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {createMemoryBlockInstantiator} from '../runtime/snapshot-block.mjs';

if (!process.argv[2]) throw Error('usage: node test/tls-fetch.mjs reuse-compiler.wasm');
const compiler = createSnapshotCompiler(new WebAssembly.Module(readFileSync(process.argv[2])), {
  dispatch: true, memoryProvider: 'external', externalProfile: 'general',
  collectMarkers: false, mem32Table32: true,
});
const pc = 0x400000n;
// mov rax,fs:[0x28]; mov rcx,gs:[-8]; jmp rel32
const code = Buffer.from('64488b04252800000065488b0c25f8ffffffe900010000', 'hex');
const frame = 0x40000, cache = 0x100000, epoch = 1n;
const memory = new WebAssembly.Memory({initial: 32, maximum: 32});
const dv = new DataView(memory.buffer);
const get = p => dv.getBigUint64(p, true);
const put = (p, x) => dv.setBigUint64(p, x, true);
const pages = new Map();
const slow = [];
function slot(page) {
  return cache + Number(((page >> 7n) ^ (page >> 21n)) & 524256n);
}
function setPage(page, host, perm) {
  pages.set(page, {host, perm});
  const s = slot(page);
  put(s + 128, page);
  put(s + 144, (epoch << 32n) | BigInt(perm));
  dv.setBigInt64(s + 152, BigInt(host) - page, true);
}
function reference(addr, width) {
  let value = 0n;
  for (let i = 0; i < width; ++i) {
    const at = BigInt.asUintN(64, addr + BigInt(i));
    const page = at & ~4095n, p = pages.get(page);
    if (!p || !(p.perm & 1)) return {fault: at};
    const b = dv.getUint8(p.host + Number(at - page));
    value |= BigInt(b) << BigInt(i * 8);
  }
  return {value};
}
const runtime = {
  __indirect_function_table: new WebAssembly.Table({element:'anyfunc', initial:4}),
  WafexResolveTailTarget(f) {
    assert.equal(Number(f), frame);
    return 0n;
  },
  WafexMemoryLoad(addr, f, width) {
    assert.equal(Number(f), frame);
    assert.equal(width, 8);
    slow.push(addr);
    const r = reference(addr, width);
    if (r.fault !== undefined) {
      put(frame + 4144, r.fault);
      dv.setUint8(frame + 1808, 1);
      return 0n;
    }
    return r.value;
  },
  WafexMemoryStore() { throw Error('unexpected store'); },
  WafexMemoryLoadVector() { throw Error("unexpected vector load"); },
  WafexMemoryStoreVector() { throw Error("unexpected vector store"); },
};
try {
  const result = compiler.compile(pc, code, 3, 32, {
    tailChaining: true, multiblock: true, hoistFastMem: true, inlineTlb: true, mem32Table32: true,
  });
  assert(result.block instanceof Uint8Array, 'real compilation required');
  assert.equal(result.telemetry.decoded, 3);
  const module = new WebAssembly.Module(result.block);
  const run = createMemoryBlockInstantiator(memory, runtime, {
    general: true, tailChaining: true, hoistFastMem: true, mem32Table32: true,
  })(module).exports.run;

  const cases = [
    // Distinct live bases on repeated execution of the same compiled block.
    {fs: 0x2000n, gs: 0x3008n},
    {fs: 0x4000n, gs: 0x2008n},
    // First load crosses a readable page; the second still uses the live GS.
    {fs: 0x1fd4n, gs: 0x3008n, cross: true},
    // Second page is write-only: the first instruction must not commit.
    {fs: 0x1fd4n, gs: 0x3008n, deny: true, cross: true},
    // Fault on the second instruction after the first result committed.
    {fs: 0x4000n, gs: 0x2004n, deny: true, cross: true},
  ];
  for (const c of cases) {
    new Uint8Array(memory.buffer, frame, 4200).fill(0);
    new Uint8Array(memory.buffer, cache, 524288).fill(0);
    pages.clear();
    for (let i = 0; i < 4; ++i) {
      const host = frame + 0x2000 + i * 4096;
      const data = new Uint8Array(memory.buffer, host, 4096);
      for (let j = 0; j < data.length; ++j) data[j] = (i * 67 + j * 17 + (j >> 8)) & 255;
      setPage(BigInt(i + 1) * 4096n, host, c.deny && i === 1 ? 2 : 3);
    }
    const rax = 0x1111111111111111n, rcx = 0x2222222222222222n;
    put(frame + 24, pc);
    put(frame + 32, rax);
    put(frame + 40, rcx);
    put(frame + 1000, c.fs);
    put(frame + 992, c.gs);
    put(frame + 3256, BigInt(cache));
    put(frame + 3264, (epoch << 32n) | 1n);
    dv.setUint32(frame + 4112, 64, true);
    slow.length = 0;
    const fsAddr = BigInt.asUintN(64, c.fs + 0x28n);
    const gsAddr = BigInt.asUintN(64, c.gs - 8n);
    const first = reference(fsAddr, 8), second = reference(gsAddr, 8);
    const fault = first.fault !== undefined ? first : second.fault !== undefined ? second : null;
    const status = run(BigInt(frame));
    assert.equal(status, fault ? 0x57465801n : 0n);
    assert.equal(dv.getUint8(frame + 1808), fault ? 1 : 0);
    assert.equal(get(frame + 32), first.fault !== undefined ? rax : first.value);
    assert.equal(get(frame + 40), fault ? rcx : second.value);
    if (fault) {
      const faultPC = first.fault !== undefined ? pc : pc + 9n;
      assert.equal(get(frame + 24), faultPC, 'precise fault RIP');
      assert.equal(get(frame + 4160), faultPC, 'precise access PC');
      assert.equal(get(frame + 4144), fault.fault);
    } else {
      assert.equal(get(frame + 24), pc + BigInt(code.length) + 0x100n);
      assert.equal(dv.getUint32(frame + 4112, true), 61, 'three instructions charged');
    }
    if (c.cross) {
      assert(slow.includes(c.fs === 0x1fd4n ? fsAddr : gsAddr), 'cross-page slow path required');
    } else {
      assert.equal(slow.length, 0, 'authorized TLB hits must stay inline');
    }
  }
  console.log('tls-fetch: live FS/GS, TLB and cross-page fault cases passed');
} finally {
  compiler.close();
}
