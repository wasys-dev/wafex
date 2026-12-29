// SPDX-License-Identifier: MIT
// CI: exercise frame-relative prologue and indirect-entry tables in real Wasm.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {createMemoryBlockInstantiator} from '../runtime/snapshot-block.mjs';

const path = process.argv[2];
if (!path) throw Error('usage: node test/frame-entry-relative-table.mjs compiler.wasm');
const compilerModule = new WebAssembly.Module(readFileSync(path));
const options = {
  dispatch: true, memoryProvider: 'external', externalProfile: 'general',
  collectMarkers: false, mem32Table32: true, multiblock: true,
};
const framed = createSnapshotCompiler(compilerModule, options);
const plain = createSnapshotCompiler(compilerModule, options);
const bases = [0x400123n, 0x519abcn];

// FEX only publishes external entries at call continuations. Conditional
// destinations alone are guest block boundaries, not new entries. Selector
// 0..4 branches directly to a continuation and 5 reaches an indirect jump.
// A negative selector is not used, so no call may touch the guest stack.
const buf = Buffer.alloc(256, 0x90);
const labels = [];
let pos = 0;
for (let i = 0; i < 5; ++i) {
  buf.set([0x48,0x83,0xf9,i,0x74,8,       // cmp rcx,i; je continuation
           0x48,0x83,0xf9,0xff,0x75,12,   // cmp rcx,-1; jne next case
           0xff,0xd3], pos);                // call rbx
  pos+=14;
  labels.push(pos);
  buf.set([0xba, i + 1, 0, 0, 0, 0xe9, 0, 0, 0, 0], pos);
  buf.writeInt32LE(0x200 - (pos + 10), pos + 6);
  pos += 10;
}
buf.set([0xff, 0xe0], pos); // jmp rax
pos += 2;
const code = buf.subarray(0, pos);

function compile(compiler, pc, frameBound) {
  const result = compiler.compile(pc, code, 64, 32);
  assert(result.block instanceof Uint8Array);
  assert(result.telemetry.blocks >= 6, 'fixture must produce multiple guest entries');
  let body = Buffer.from(result.block);
  if (frameBound) {
    assert.equal(compiler.preRAColdControl(5), 1n, 'frame binding must be certified');
    const off = body.length - 19;
    assert(off >= 8);
    assert.deepEqual([...body.subarray(off, off + 11)], [0, 17, 8, ...Buffer.from('wafex.fp')]);
    assert.equal(body.readBigUInt64LE(off + 11), pc);
    body = body.subarray(0, off);
  }
  return body;
}

function readUleb(bytes, cursor, end) {
  let value = 0;
  for (let shift = 0; shift < 35 && cursor.p < end; shift += 7) {
    const byte = bytes[cursor.p++];
    value += (byte & 127) * 2 ** shift;
    if (!(byte & 128)) return value;
  }
  throw Error('invalid ULEB in generated module');
}

// Require the hash-and-mask br_table shape, rather than silently passing with
// only the linear fallback. The positive i32.const mask uses signed LEB but
// its nonnegative value is also the unsigned LEB value.
function countHashTables(body) {
  let p = 8, found = 0;
  while (p < body.length) {
    const id = body[p++];
    const cursor = {p};
    const size = readUleb(body, cursor, body.length);
    const end = cursor.p + size;
    assert(end <= body.length);
    if (id === 10) {
      for (let i = cursor.p; i + 6 < end; ++i) {
        if (body[i] !== 0xa7 || body[i + 1] !== 0x41) continue; // i32.wrap_i64; i32.const
        const at = {p: i + 2};
        const mask = readUleb(body, at, end);
        const size = mask + 1;
        if (size < 8 || size > 256 || (size & (size - 1)) ||
            body[at.p++] !== 0x71 || body[at.p++] !== 0x0e) continue; // i32.and; br_table
        if (readUleb(body, at, end) !== size) continue;
        let valid = true;
        for (let j = 0; j <= size; ++j) {
          if (readUleb(body, at, end) > 128) valid = false;
        }
        if (valid) ++found;
      }
    }
    p = end;
  }
  return found;
}

const memory = new WebAssembly.Memory({initial: 32, maximum: 32});
const instantiate = createMemoryBlockInstantiator(memory, {
  WafexMemoryStore(){ throw Error('unexpected CALL stack store'); },
}, {general: true, mem32Table32: true});
const view = new DataView(memory.buffer);
const frame = 0x1000;
function run(fn, base, selector, target) {
  new Uint8Array(memory.buffer, frame, 4200).fill(0);
  const set64 = (p, v) => view.setBigUint64(frame + p, v, true);
  const get64 = p => view.getBigUint64(frame + p, true);
  set64(24, base);
  set64(32, BigInt.asUintN(64, target)); // RAX
  set64(40, BigInt(selector));             // RCX
  set64(48, 0x777n);                     // RDX
  view.setUint32(frame + 4112, 64, true);
  const status = fn(BigInt(frame));
  return {
    status, rip: get64(24), rax: get64(32), rcx: get64(40), rdx: get64(48),
    budget: view.getUint32(frame + 4112, true),
  };
}

try {
  assert.equal(framed.preRAColdControl(8, 1n), 1n);
  const first = compile(framed, bases[0], true);
  const second = compile(framed, bases[1], true);
  assert.deepEqual(first, second, 'frame-bound code must be independent of entry VA');
  console.log('Relative hash table count',countHashTables(first));
  assert(countHashTables(first) >= 2, 'both prologue and indirect hash tables must be emitted');
  const relocated = instantiate(new WebAssembly.Module(first)).exports.run;
  for (const base of bases) {
    const reference = instantiate(new WebAssembly.Module(compile(plain, base, false))).exports.run;
    for (let i = 0; i < labels.length; ++i) {
      // Take the direct conditional path, then the dynamic in-region path.
      for (const selector of [i, 5]) {
        const target = base + BigInt(labels[i]);
        const expected = run(reference, base, selector, target);
        const actual = run(relocated, base, selector, target);
        assert.deepEqual(actual, expected);
        assert.equal(actual.rdx, BigInt(i + 1), 'internal target must execute');
        assert.equal(actual.rip, base + 0x200n);
      }
    }
    // Targets outside this region must not select a block even when the
    // reduced hash bucket collides. Sweep more than the maximum table size.
    for (let offset = 0x400; offset < 0x800; ++offset) {
      const target = base + BigInt(offset);
      const actual = run(relocated, base, 5, target);
      assert.deepEqual(actual, run(reference, base, 5, target));
      assert.equal(actual.rip, target);
      assert.equal(actual.rdx, 0x777n, 'miss must not execute a target body');
    }
    const target = base - 0x100n;
    assert.deepEqual(run(relocated, base, 5, target), run(reference, base, 5, target));
  }
  console.log('frame-entry-relative-table: relocated hits, misses and reference passed');
} finally {
  framed.close();
  plain.close();
}
