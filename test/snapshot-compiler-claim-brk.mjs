// SPDX-License-Identifier: MIT
// A tiny memory32 reactor exercises the real snapshot compiler host syscalls.
// Its break and bump allocator model the separate libc break in the SDK.
import assert from 'node:assert/strict';
import {webcrypto} from 'node:crypto';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';

globalThis.crypto ??= webcrypto;

const uleb = value => {
  const out = [];
  do {
    let byte = value & 0x7f;
    value >>>= 7;
    if (value) byte |= 0x80;
    out.push(byte);
  } while (value);
  return out;
};
const sleb = value => {
  const out = [];
  for (;;) {
    const byte = value & 0x7f;
    value >>= 7;
    if ((value === 0 && !(byte & 0x40)) || (value === -1 && (byte & 0x40))) {
      out.push(byte);
      return out;
    }
    out.push(byte | 0x80);
  }
};
const vec = items => [...uleb(items.length), ...items.flat()];
const name = str => {
  const bytes = [...Buffer.from(str)];
  return [...uleb(bytes.length), ...bytes];
};
const section = (id, bytes) => [id, ...uleb(bytes.length), ...bytes];
const type = (params, results) => [0x60, ...vec(params), ...vec(results)];
const body = (locals, ops) => {
  const bytes = [...vec(locals), ...ops, 0x0b];
  return [...uleb(bytes.length), ...bytes];
};
const i32 = 0x7f;
const c = n => [0x41, ...sleb(n)];
const get = n => [0x23, ...uleb(n)];
const set = n => [0x24, ...uleb(n)];
const local = n => [0x20, ...uleb(n)];
const exp = (label, kind, index) => [...name(label), kind, ...uleb(index)];

// Global 0: process-args pointer; 1: libc break; 2: failure mode;
// 3: number of calls to __wasm_brk_update.
const global = (mutable, value) => [i32, mutable, ...c(value), 0x0b];
const types = [type([i32,i32,i32,i32,i32,i32], [i32]), type([], []),
  type([i32], [i32]), type([], [i32]), type([i32], [])];
const imports = [
  [...name('env'), ...name('memory'), 0x02, 0x03, ...uleb(512), ...uleb(4096)],
  [...name('linux'), ...name('syscall'), 0x00, ...uleb(0)],
];
// Function 0 is the imported syscall. Functions 1..7 are below.
const exports = [
  exp('__wasm_process_args', 0x03, 0), exp('__init_libc', 0x00, 1),
  exp('__libc_start_init', 0x00, 1), exp('__wasm_call_ctors', 0x00, 2),
  exp('__wasm_brk_update', 0x00, 3), exp('WafexCompileSnapshot', 0x00, 1),
  exp('WafexCloseCompiler', 0x00, 1), exp('WafexFrontendReuseControl', 0x00, 1),
  exp('fixture_syscall', 0x00, 0), exp('fixture_alloc', 0x00, 4),
  exp('fixture_brk', 0x00, 5), exp('fixture_fail', 0x00, 6),
  exp('fixture_claims', 0x00, 7),
];
const code = [
  body([], []), // no-op startup and shutdown
  body([], [0x3f,0x00, ...c(65536), 0x6c, ...set(1)]), // initial libc break
  body([], [
    ...get(3), ...c(1), 0x6a, ...set(3),
    ...get(2), ...c(1), 0x46, 0x04,0x40, ...c(0), 0x0f,0x0b,
    // A faulty callback claiming success without growing memory.
    ...get(2), ...c(2), 0x46, 0x04,0x40, ...local(0), 0x0f,0x0b,
    ...local(0), ...c(16), 0x76, 0x3f,0x00, 0x6b, 0x40,0x00,
    ...c(-1), 0x46, 0x04,0x40, ...c(0), 0x0f,0x0b,
    ...local(0), ...set(1), ...local(0),
  ]),
  body([[1,i32]], [
    ...get(1), 0x22,0x00, ...c(16), 0x6a, ...set(1),
    ...c(1), 0x40,0x00, 0x1a, ...local(0),
  ]), // bump libc break and ensure the returned bytes are writable
  body([], get(1)),
  body([], [...local(0), ...set(2)]),
  body([], get(3)),
];
const module = new WebAssembly.Module(new Uint8Array([
  0x00,0x61,0x73,0x6d,0x01,0x00,0x00,0x00,
  ...section(1, vec(types)), ...section(2, vec(imports)),
  ...section(3, vec([[1],[1],[2],[3],[3],[4],[3]])),
  ...section(6, vec([global(0,0),global(1,0),global(1,0),global(1,0)])),
  ...section(7, vec(exports)), ...section(10, vec(code)),
]));

let e, memory;
const compiler = createSnapshotCompiler(module, {
  compilerMem32: true,
  onReady(exports, mem) { e = exports; memory = mem; },
});
const page = 65536;
const map = size => e.fixture_syscall(222, 0, size, 3, 34, -1);
const fill = (ptr, size, value) => new Uint8Array(memory.buffer, ptr, size).fill(value);
const check = (ptr, size, value) => {
  const bytes = new Uint8Array(memory.buffer, ptr, size);
  assert(bytes.every(byte => byte === value), 'mapping contents were overwritten');
};
try {
  const size1 = page + 1, size2 = 2 * page + 1;
  const start1 = memory.buffer.byteLength;
  const p1 = map(size1) >>> 0;
  assert.equal(p1, start1);
  assert.equal(e.fixture_claims(), 1);
  assert.equal(e.fixture_brk(), start1 + 2 * page);
  fill(p1, size1, 0x51);
  const a1 = e.fixture_alloc() >>> 0;
  assert(a1 >= p1 + 2 * page, 'first libc allocation overlaps map 1');
  fill(a1, 16, 0xa1);
  check(p1, size1, 0x51);

  const start2 = memory.buffer.byteLength;
  const p2 = map(size2) >>> 0;
  assert.equal(p2, start2);
  assert.equal(e.fixture_claims(), 2);
  assert.equal(e.fixture_brk(), start2 + 3 * page);
  fill(p2, size2, 0x52);
  const a2 = e.fixture_alloc() >>> 0;
  assert(a2 >= p2 + 3 * page, 'second libc allocation overlaps map 2');
  fill(a2, 16, 0xa2);
  check(p1, size1, 0x51);
  check(p2, size2, 0x52);
  check(a1, 16, 0xa1);

  for (const mode of [1, 2]) {
    const end = memory.buffer.byteLength;
    const oldBreak = e.fixture_brk();
    e.fixture_fail(mode);
    assert.equal(map(17), -12, 'failed reservation must return ENOMEM, never a pointer');
    assert.equal(memory.buffer.byteLength, end);
    assert.equal(e.fixture_brk(), oldBreak);
    assert.throws(() => e.fixture_syscall(215, end, 17, 0, 0, 0),
      'failed reservation must not publish a mapping');
  }
  assert.equal(e.fixture_claims(), 4);
  e.fixture_fail(0);
  const end = memory.buffer.byteLength;
  assert.equal(map(4097 * page), -12, 'memory.grow failure must return ENOMEM');
  assert.equal(memory.buffer.byteLength, end);
  assert.throws(() => e.fixture_syscall(215, end, 4097 * page, 0, 0, 0));
  assert.equal(e.fixture_claims(), 5);
  const p3 = map(17) >>> 0;
  assert.equal(e.fixture_claims(), 6, 'a failed claim must not disable subsequent reservations');
  assert(p3 >= p2 + 3 * page);
  check(p1, size1, 0x51);
  check(p2, size2, 0x52);
  console.log('snapshot compiler map and libc break regression passed');
} finally {
  compiler.close();
}
