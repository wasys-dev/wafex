// SPDX-License-Identifier: MIT
// CI: execute the actual frame-bound blocks through the shared Wasm table.
// No host-side RIP writes between A -> B -> C: each predecessor must publish it.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {createMemoryBlockInstantiator} from '../runtime/snapshot-block.mjs';

const path = process.argv[2];
if (!path) throw Error('usage: node test/frame-entry-tail.mjs reuse-compiler.wasm');

const compiler = createSnapshotCompiler(new WebAssembly.Module(readFileSync(path)), {
  dispatch: true, memoryProvider: 'external', externalProfile: 'general',
  collectMarkers: false, mem32Table32: true,
});
const base0 = 0x400000n, base1 = 0x500000n;
const a = 'e9fb000000';                 // jmp B
const b = 'ffe0';                       // jmp rax (C)
const c = '488d1540000000e9f4000000';   // lea rdx,[rip+0x40]; jmp D
const fault = '488d1540000000488b10';    // lea rdx,[rip+0x40]; mov rdx,[rax]
const frame = 0x1000, epoch = 0x8000, tail = 0x9000;

function checkModule(bytes) {
  const module = new WebAssembly.Module(bytes);
  assert(!WebAssembly.Module.imports(module).some(x => x.kind === 'global'),
    'frame binding must not import a PC global');
  // A shared module must not carry mutable private MIC globals.
  let p = 8;
  function readUleb() {
    let n = 0;
    for (let s = 0; s < 35; s += 7) {
      assert(p < bytes.length, 'truncated section');
      const v = bytes[p++];
      n += (v & 127) * 2 ** s;
      if (!(v & 128)) return n;
    }
    throw Error('invalid section size');
  }
  while (p < bytes.length) {
    const id = bytes[p++], size = readUleb();
    assert.notEqual(id, 6, 'frame binding must not define private globals');
    p += size;
    assert(p <= bytes.length, 'truncated section payload');
  }
  return module;
}
function compile(pc, hex, count) {
  const result = compiler.compile(pc, Buffer.from(hex, 'hex'), count, 32,
    {tailChaining: true, mem32Table32: true});
  assert(result.block instanceof Uint8Array);
  assert.equal(result.telemetry.decoded, count);
  assert.equal(compiler.preRAColdControl(5), 1n, 'frame proof required');
  const bytes = Buffer.from(result.block);
  const off = bytes.length - 19;
  assert(off >= 8);
  assert.deepEqual([...bytes.subarray(off, off + 11)],
    [0, 17, 8, ...Buffer.from('wafex.fp')]);
  assert.equal(bytes.readBigUInt64LE(off + 11), pc);
  const body = bytes.subarray(0, off);
  return {body, module: checkModule(body)};
}

try {
  assert.equal(compiler.preRAColdControl(8, 1n), 1n);
  function pair(offset, hex, count) {
    const x = compile(base0 + offset, hex, count);
    const y = compile(base1 + offset, hex, count);
    assert.deepEqual(x.body, y.body, 'module bytes must be independent of entry PC');
    return x.module;
  }
  const ma = pair(0n, a, 1);
  const mb = pair(0x100n, b, 1);
  const mc = pair(0x200n, c, 2);
  const mf = pair(0x200n, fault, 2);

  const memory = new WebAssembly.Memory({initial: 32, maximum: 32});
  const table = new WebAssembly.Table({element: 'anyfunc', initial: 4});
  const view = new DataView(memory.buffer);
  const get64 = p => view.getBigUint64(p, true);
  const set64 = (p, v) => view.setBigUint64(p, v, true);
  const get32 = p => view.getUint32(p, true);
  const set32 = (p, v) => view.setUint32(p, v, true);
  let base = base0, faults = 0;
  const targets = [];
  const runtime = {
    __indirect_function_table: table,
    WafexResolveTailTarget(arg) {
      assert.equal(Number(arg), frame);
      const rip = get64(frame + 24);
      targets.push(rip);
      if (rip === base + 0x100n) return 2n;
      if (rip === base + 0x200n) return 3n;
      if (rip === base + 0x300n) return 0n; // dispatcher fallback
      throw Error('unexpected tail target ' + rip.toString(16));
    },
    WafexMemoryLoad(address, arg, width) {
      assert.equal(Number(arg), frame);
      assert.equal(address, base + 0x200n);
      assert.equal(width, 8);
      faults++;
      view.setUint8(frame + 1808, 1);
      return 0n;
    },
  };
  const instantiate = createMemoryBlockInstantiator(memory, runtime,
    {general: true, tailChaining: true, mem32Table32: true});
  const runA = instantiate(ma).exports.run;
  const runB = instantiate(mb).exports.run;
  const runC = instantiate(mc).exports.run;
  const runFault = instantiate(mf).exports.run;
  table.set(2, runB);
  table.set(3, runC);
  set64(epoch, 1n);
  set64(tail, 1n);
  function reset(pc, budget) {
    new Uint8Array(memory.buffer, frame, 4200).fill(0);
    set64(frame + 24, pc);
    set64(frame + 32, base + 0x200n); // RAX: indirect branch target
    set64(frame + 48, 0x2222n);       // RDX: LEA result
    set64(frame + 1920, BigInt(epoch));
    set64(frame + 3344, BigInt(tail));
    set32(frame + 4112, budget);
    targets.length = 0;
    faults = 0;
  }
  for (base of [base0, base1]) {
    reset(base, 64);
    assert.equal(runA(BigInt(frame)), 0n, 'dispatcher return');
    assert.deepEqual(targets, [base + 0x100n, base + 0x200n, base + 0x300n]);
    assert.equal(get64(frame + 24), base + 0x300n);
    assert.equal(get64(frame + 48), base + 0x247n);
    assert.equal(get32(frame + 4112), 60, 'four guest instructions charged');
    assert.equal(faults, 0);

    reset(base, 2);
    assert.equal(runA(BigInt(frame)), 0n, 'budget yield');
    assert.equal(get64(frame + 24), base + 0x200n, 'yield at C entry');
    assert.equal(get64(frame + 48), 0x2222n, 'C must not execute without budget');
    assert.equal(get32(frame + 4112), 0);

    table.set(3, runFault);
    reset(base, 64);
    set64(frame + 32, base + 0x200n);
    assert.equal(runA(BigInt(frame)), 0x57465801n, 'fault must return to dispatcher');
    assert.equal(faults, 1);
    assert.equal(get64(frame + 24), base + 0x207n, 'faulting instruction RIP');
    assert.equal(get64(frame + 48), base + 0x247n, 'prior LEA committed');
    assert.equal(get64(frame + 4160), base + 0x207n, 'fault access PC');
    table.set(3, runC);
  }
  // A frame-bound retry may start in the last two bytes of a page, but
  // a fetch of the prefix alone must never claim both pages.
  const boundary = 0xffen;
  const padded = a + '90'.repeat(10);
  const prefix = compiler.compile(base0+boundary, Buffer.from('e9fb','hex'), 1, 32,
    {tailChaining:true,mem32Table32:true});
  assert.equal(prefix.needPage,base0+0x1000n);
  assert.equal(compiler.preRAColdControl(5),0n);
  assert(compiler.compile(base0+boundary,Buffer.from(padded,'hex'),1,32,
    {tailChaining:true,mem32Table32:true}).block);
  assert.equal(compiler.preRAColdControl(5),0n,'off unless explicitly admitted');
  assert.equal(compiler.preRAColdControl(11,1n),1n);
  const crossA = instantiate(pair(boundary,padded,1)).exports.run;
  assert.equal(compiler.getLastDecodedBytes(),5);
  for (base of [base0+boundary,base1+boundary]) {
    reset(base,64);
    assert.equal(crossA(BigInt(frame)),0n);
    assert.deepEqual(targets,[base+0x100n,base+0x200n,base+0x300n]);
    assert.equal(get64(frame+24),base+0x300n);
    assert.equal(get32(frame+4112),60);
  }
  assert.equal(compiler.preRAColdControl(11,0n),0n);
  console.log('frame-entry-tail: two-page retry and moved chain passed');
  table.set(2, null);
  table.set(3, null);

  // Exercise terminal memory targets with live values, relocated code, a
  // denied read, and a budget yield. Neither a previously read target nor
  // the compile-time RIP may be substituted for the runtime load.
  const jumpCases = [
    {hex: 'ff2520000000', disp: 0x20n},
    {hex: 'ff25e0ffffff', disp: -0x20n},
  ].map(({hex, disp}) => {
    const x = compile(base0 + 0x400n, hex, 1);
    const y = compile(base1 + 0x400n, hex, 1);
    assert.deepEqual(x.body, y.body, 'RIP-relative load must bind at runtime');
    return {module: x.module, disp};
  });
  const ret0 = compile(base0 + 0x600n, 'c3', 1);
  const ret1 = compile(base1 + 0x600n, 'c3', 1);
  assert.deepEqual(ret0.body, ret1.body, 'return body must bind at runtime');

  let expectedAddress = 0n, target = 0n, failRead = false, reads = 0;
  const leafRuntime = {
    __indirect_function_table: table,
    WafexResolveTailTarget(arg) {
      assert.equal(Number(arg), frame);
      assert.equal(get64(frame + 24), target);
      return 0n;
    },
    WafexMemoryLoad(address, arg, width) {
      assert.equal(Number(arg), frame);
      assert.equal(address, expectedAddress);
      assert.equal(width, 8);
      reads++;
      if (failRead) {
        view.setUint8(frame + 1808, 1);
      }
      return target;
    },
  };
  const leafInstantiate = createMemoryBlockInstantiator(memory, leafRuntime,
    {general: true, tailChaining: true, mem32Table32: true});
  const runJumps = jumpCases.map(({module}) => leafInstantiate(module).exports.run);
  const runRet = leafInstantiate(ret0.module).exports.run;
  const rsp = frame + 32 + 4 * 8;
  for (base of [base0, base1]) {
    for (let i = 0; i < jumpCases.length; i++) {
      const pc = base + 0x400n;
      expectedAddress = pc + 6n + jumpCases[i].disp;
      for (const delta of [0x800n, 0x900n]) {
        target = base + delta;
        failRead = false;
        reads = 0;
        reset(pc, 64);
        assert.equal(runJumps[i](BigInt(frame)), 0n);
        assert.equal(reads, 1, 'one live target read');
        assert.equal(get64(frame + 24), target);
        assert.equal(get32(frame + 4112), 63);
      }
      failRead = true;
      reads = 0;
      reset(pc, 64);
      assert.equal(runJumps[i](BigInt(frame)), 0x57465801n);
      assert.equal(reads, 1);
      assert.equal(get64(frame + 24), pc, 'faulting jump RIP');
      assert.equal(get64(frame + 4160), pc, 'fault access PC');

      failRead = false;
      reads = 0;
      reset(pc, 0);
      assert.equal(runJumps[i](BigInt(frame)), 0n);
      assert.equal(reads, 0, 'no load on budget yield');
      assert.equal(get64(frame + 24), pc);
      assert.equal(get32(frame + 4112), 0);
    }

    const pc = base + 0x600n;
    expectedAddress = 0xabc000n;
    target = base + 0xa00n;
    for (const fail of [false, true]) {
      failRead = fail;
      reads = 0;
      reset(pc, 64);
      set64(rsp, expectedAddress);
      assert.equal(runRet(BigInt(frame)), fail ? 0x57465801n : 0n);
      assert.equal(reads, 1);
      assert.equal(get64(rsp), expectedAddress + (fail ? 0n : 8n),
        'RET must only advance RSP after a successful read');
      assert.equal(get64(frame + 24), fail ? pc : target);
      if (fail) {
        assert.equal(get64(frame + 4160), pc);
      } else {
        assert.equal(get32(frame + 4112), 63);
      }
    }
  }
  console.log('frame-entry-tail: direct, indirect, dispatcher, budget and fault passed');
} finally {
  compiler.close();
}
