// SPDX-License-Identifier: MIT
// CI: a fixed indirect target must not become entry-relative just because it
// equals one compilation's entry. Check both byte equality and real execution.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {createMemoryBlockInstantiator} from '../runtime/snapshot-block.mjs';

const path = process.argv[2];
if (!path) throw Error('usage: node test/frame-tail-target.mjs reuse-compiler.wasm');
const compiler = createSnapshotCompiler(new WebAssembly.Module(readFileSync(path)), {
  dispatch: true, memoryProvider: 'external', externalProfile: 'general',
  collectMarkers: false, mem32Table32: true,
});
const pc0 = 0x400000n, pc1 = 0x500000n;
function compile(pc, hex, count) {
  const result = compiler.compile(pc, Buffer.from(hex, 'hex'), count, 32,
    {tailChaining: true, mem32Table32: true});
  assert.equal(compiler.preRAColdControl(5), 1n, 'frame proof required');
  const bytes = Buffer.from(result.block), off = bytes.length - 19;
  assert(off >= 8);
  assert.deepEqual([...bytes.subarray(off, off + 11)], [0, 17, 8, ...Buffer.from('wafex.fp')]);
  assert.equal(bytes.readBigUInt64LE(off + 11), pc);
  return bytes.subarray(0, off);
}
try {
  assert.equal(compiler.preRAColdControl(8, 1n), 1n);
  // MOVABS RAX,0x400000; JMP RAX. Only pc0 happens to equal the literal.
  const literal = '48b80000400000000000ffe0';
  const fixed0 = compile(pc0, literal, 2);
  assert.deepEqual(fixed0, compile(pc1, literal, 2), 'literal tail must be PC independent');
  // JMP short to the entry really is relative; exercise it at both PCs too.
  const loop0 = compile(pc0, 'ebfe', 1);
  assert.deepEqual(loop0, compile(pc1, 'ebfe', 1), 'relative self tail must be PC independent');

  const memory = new WebAssembly.Memory({initial: 32, maximum: 32});
  const table = new WebAssembly.Table({element: 'anyfunc', initial: 4});
  const view = new DataView(memory.buffer);
  const get64 = p => view.getBigUint64(p, true);
  const set64 = (p, v) => view.setBigUint64(p, v, true);
  const frame = 0x1000, epoch = 0x8000, tail = 0x9000;
  let loop = false;
  const seen = [];
  const runtime = {
    __indirect_function_table: table,
    WafexResolveTailTarget(arg) {
      assert.equal(Number(arg), frame);
      seen.push(get64(frame + 24));
      return loop ? 1n : 0n;
    },
  };
  const instantiate = createMemoryBlockInstantiator(memory, runtime,
    {general: true, tailChaining: true, mem32Table32: true});
  const fixed = instantiate(new WebAssembly.Module(fixed0)).exports.run;
  const self = instantiate(new WebAssembly.Module(loop0)).exports.run;
  table.set(1, self);
  set64(epoch, 1n);
  set64(tail, 1n);
  function reset(pc) {
    new Uint8Array(memory.buffer, frame, 4200).fill(0);
    set64(frame + 24, pc);
    set64(frame + 1920, BigInt(epoch));
    set64(frame + 3344, BigInt(tail));
    view.setUint32(frame + 4112, 8, true);
    seen.length = 0;
  }
  for (const pc of [pc0, pc1]) {
    loop = false;
    reset(pc);
    assert.equal(fixed(BigInt(frame)), 0n);
    // At pc0 the indirect target equals the live entry. Dynamic in-region
    // dispatch can loop locally and must stop after four two-op iterations.
    // At pc1 the same bytes must exit to pc0 after just one iteration.
    const remaining = view.getUint32(frame + 4112, true);
    console.log('literal tail', pc, 'resolved', seen, 'budget', remaining);
    assert.equal(get64(frame + 24), pc0);
    assert.equal(get64(frame + 32), pc0);
    if (pc === pc0 && !seen.length) {
      assert.equal(remaining, 0, 'local loop must retire the whole budget');
    } else {
      assert.deepEqual(seen, [pc0], 'absolute target must dispatch at the literal RIP');
      assert.equal(remaining, 6, 'nonlocal exit charges one block');
    }

    loop = true;
    reset(pc);
    assert.equal(self(BigInt(frame)), 0n);
    assert.equal(get64(frame + 24), pc, 'relative self tail must use the current entry');
    assert.equal(view.getUint32(frame + 4112, true), 0, 'self tail must yield on budget');
    assert(seen.every(rip => rip === pc));
  }
  table.set(1, null);
  console.log('frame-tail-target: fixed and relative tails passed');
} finally {
  compiler.close();
}
