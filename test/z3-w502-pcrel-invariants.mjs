// SPDX-License-Identifier: MIT
// Z3 W502k / Desktop #53: PIC & PC-Relocation Invariant Guardrail
// Verifies 100% byte-exact template relocation across displaced 4KiB-aligned
// ASLR bases (including >4GiB displacement) in BOTH mem32 and mem64 modes for
// RIP-relative LEA/load/store/ADD, JMP/JCC rel32, same-page & cross-page CALL
// rel32 (+ P2-peek), multi-block loop, and multi-branch dispatch chains, plus
// fail-closed P2-mutation and op=15 reloc-slot corruption checks.
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';

const [reusePath] = process.argv.slice(2);
assert(reusePath, 'usage: node test/z3-w502-pcrel-invariants.mjs <reuse-compiler.wasm>');

const reuseMod = new WebAssembly.Module(fs.readFileSync(reusePath));
const BASE_FLAGS_MEM32 = 2 | 0x100 | 0x200 | 0x400 | 0x1000 | 0x8000 | 0x01000000;
const BASE_FLAGS_MEM64 = 2 | 0x100 | 0x400 | 0x1000 | 0x8000 | 0x01000000;
const REUSE_FLAG = 0x04000000;
const MAX_INSNS = 64;
const MEM_PAGES = 16384;

function randomFillSync(target) {
  for (let off = 0; off < target.byteLength; off += 65536) {
    crypto.randomFillSync(target.subarray(off, Math.min(off + 65536, target.byteLength)));
  }
}

function makeCompiler(mod) {
  const memory = new WebAssembly.Memory({ address: 'i64', shared: true, initial: 512n, maximum: 262144n });
  const dv = () => new DataView(memory.buffer);
  const u8 = (p, n) => new Uint8Array(memory.buffer, Number(p), Number(n));
  const put64 = (p, v) => dv().setBigUint64(Number(p), BigInt(v), true);
  let thread = 0n;
  let e = null;
  let traps = 0;
  function reserveCompilerMap(length) {
    const begin = memory.buffer.byteLength;
    const end = begin + Math.ceil(length / 65536) * 65536;
    if (e && typeof e.__wasm_brk_update === 'function') {
      assert.equal(e.__wasm_brk_update(BigInt(end)), BigInt(end));
    } else {
      memory.grow(BigInt(Math.ceil(length / 65536)));
    }
    return BigInt(begin);
  }
  const mappings = new Map();
  let curPc = 0n, curBytes = null, curFlags = 0, curResult = null;
  function syscall(number, ...args) {
    const [a, b, c] = args.map(Number);
    switch (Number(number)) {
      case 113: {
        const ns = process.hrtime.bigint();
        put64(b, ns / 1000000000n);
        put64(b + 8, ns % 1000000000n);
        return 0n;
      }
      case 66: {
        let total = 0;
        for (let i = 0; i < c; i++) {
          const p = dv().getBigUint64(b + 16 * i, true);
          const n = dv().getBigUint64(b + 16 * i + 8, true);
          process.stderr.write(Buffer.from(u8(p, n)));
          total += Number(n);
        }
        return BigInt(total);
      }
      case 245: {
        const text = new TextEncoder().encode('wafex-pcrel-inv\0');
        dv().setUint32(a, 256, true);
        dv().setUint32(a + 8, 1, true);
        put64(a + 16, a + 32); put64(a + 24, a + 48); put64(a + 32, a + 224);
        [6, 65536, 25, a + 192, 0, 0].forEach((v, i) => put64(a + 56 + 8 * i, v));
        randomFillSync(u8(a + 192, 16));
        u8(a + 224, text.length).set(text);
        return 0n;
      }
      case 244: thread = args[0]; return 0n;
      case 278: randomFillSync(u8(a, b)); return BigInt(b);
      case 172: case 96: case 178: return 1n;
      case 222: { const p = reserveCompilerMap(b); mappings.set(p, b); return p; }
      case 215: mappings.delete(args[0]); return 0n;
      case 64: process.stderr.write(Buffer.from(u8(b, c))); return BigInt(c);
      case 48: case 123: case 167: case 226: case 233: return -38n;
      default: throw new Error('unexpected syscall ' + number);
    }
  }
  const imports = {
    env: { memory },
    linux: { syscall, get_thread_area: () => thread },
    linux_user_poll: { poll_needed: () => 0 },
    pilot: {
      marker() {},
      operation() {},
      request(ptr) {
        const a = Number(ptr);
        put64(a, curPc);
        [MAX_INSNS, MEM_PAGES, curBytes.length, curFlags].forEach((v, i) => dv().setUint32(a + 8 + 4 * i, v, true));
        u8(a + 24, curBytes.length).set(curBytes);
      },
      result(ptr, len, decoded, blocks, ops, reads) {
        curResult = { len: Number(len), decoded: Number(decoded), blocks: Number(blocks), ops: Number(ops), reads: Number(reads) };
      },
    },
  };
  for (const { module: ns, name, kind } of WebAssembly.Module.imports(mod)) {
    if (kind === 'function') (imports[ns] ??= {})[name] ??= () => { throw new Error(`unexpected import ${ns}.${name}`); };
  }
  e = new WebAssembly.Instance(mod, imports).exports;
  const args = dv().getBigUint64(Number(e.__wasm_process_args.value), true);
  syscall(245, args, 262144n);
  e.__init_libc(dv().getBigUint64(Number(args) + 24, true), dv().getBigUint64(Number(args) + 32, true));
  e.__libc_start_init();
  e.__wasm_call_ctors();

  const ctrl = (op, arg0 = 0n, arg1 = 0) => e.WafexFrontendReuseControl(op, BigInt(arg0), arg1 >>> 0);
  const bp = (op, arg0 = 0n, arg1 = 0) => e.WafexBranchPageControl(op, BigInt(arg0), arg1 >>> 0);
  const stat = idx => Number(ctrl(1, 0n, idx));

  function compileOne(pc, bytes, flags, p2Bytes = null) {
    curPc = BigInt(pc);
    curBytes = bytes;
    curFlags = flags >>> 0;
    curResult = null;
    try {
      let status = e.WafexCompileSnapshot(0x4d430001);
      if (status === 5 && p2Bytes) {
        const reqP2 = bp(0, 0n, 0);
        const ptr = bp(1, reqP2, p2Bytes.length);
        assert(ptr !== 0n, 'failed to stage P2');
        u8(ptr, p2Bytes.length).set(p2Bytes);
        curResult = null;
        status = e.WafexCompileSnapshot(0x4d430001);
      }
      return { status, result: curResult };
    } catch {
      ++traps;
      return { status: -1, result: null };
    }
  }
  function exportTplWire() {
    const len = Number(ctrl(12));
    if (len <= 0) return new Uint8Array(0);
    return Uint8Array.from(u8(ctrl(13), len));
  }
  function importTplWire(wire) {
    const ptr = ctrl(14, 0n, wire.length);
    if (ptr === 0n) return false;
    u8(ptr, wire.length).set(wire);
    return ctrl(15) === 1n;
  }
  return { ctrl, stat, compileOne, exportTplWire, importTplWire, getTraps: () => traps };
}

function fnv64(bytes) {
  let h = 0xcbf29ce484222325n;
  const mask = 0xffffffffffffffffn;
  for (let i = 0; i < bytes.length; ++i) {
    h ^= BigInt(bytes[i]);
    h = (h * 0x100000001b3n) & mask;
  }
  return h;
}

const P2_RET7 = Uint8Array.from([0x90, 0x90, 0x90, 0x90, 0x90, 0xb8, 0x07, 0x00, 0x00, 0x00, 0x83, 0xf8, 0x07, 0x75, 0xfe, 0xc3]);
const P2_RET8 = Uint8Array.from([0x90, 0x90, 0x90, 0x90, 0x90, 0xb8, 0x08, 0x00, 0x00, 0x00, 0x83, 0xf8, 0x08, 0x75, 0xfe, 0xc3]);

const SHAPES = [
  { name: 'rip_lea', bytes: Uint8Array.from([0x48, 0x8d, 0x05, 0x10, 0x00, 0x00, 0x00, 0xc3]) },
  { name: 'rip_load', bytes: Uint8Array.from([0x48, 0x8b, 0x05, 0x10, 0x00, 0x00, 0x00, 0xc3]) },
  { name: 'rip_store', bytes: Uint8Array.from([0x48, 0x89, 0x05, 0x10, 0x00, 0x00, 0x00, 0xc3]) },
  { name: 'rip_add', bytes: Uint8Array.from([0x48, 0x03, 0x05, 0x10, 0x00, 0x00, 0x00, 0xc3]) },
  { name: 'jmp_jcc_rel32', bytes: Uint8Array.from([0x48, 0x85, 0xc0, 0x0f, 0x84, 0x0b, 0x00, 0x00, 0x00, 0x48, 0xff, 0xc0, 0xe9, 0x03, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90, 0xc3]) },
  { name: 'call_same_page', bytes: Uint8Array.from([0xe8, 0x01, 0x00, 0x00, 0x00, 0xc3, 0xb8, 0x2a, 0x00, 0x00, 0x00, 0x83, 0xf8, 0x2a, 0x75, 0xfe, 0xc3]) },
  { name: 'loop_diamond', bytes: Uint8Array.from([0x31, 0xc9, 0x48, 0x85, 0xc0, 0x74, 0x08, 0x48, 0xff, 0xc1, 0x48, 0xff, 0xc8, 0xeb, 0xf3, 0xc3]) },
  { name: 'multi_entry_chain', bytes: Uint8Array.from([
    0x48, 0x85, 0xff, 0x74, 0x1e,
    0x48, 0x83, 0xff, 0x01, 0x74, 0x18,
    0x48, 0x83, 0xff, 0x02, 0x74, 0x12,
    0x48, 0x83, 0xff, 0x03, 0x74, 0x0c,
    0x48, 0x83, 0xff, 0x04, 0x74, 0x06,
    0xb8, 0x00, 0x00, 0x00, 0x00, 0xc3,
    0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3,
  ]) },
  { name: 'call_cross_page_p2', bytes: Uint8Array.from([0xe8, 0x00, 0x10, 0x00, 0x00, 0xc3]), p2: P2_RET7 },
];

const BASES = [0x10000000n, 0x555512340000n, 0x7fff98760000n];

function runMode(label, baseFlags) {
  const c = makeCompiler(reuseMod);
  c.ctrl(0, 1n, 256);
  c.ctrl(2, 0n, 0);
  c.ctrl(10, 0n, 1);
  c.ctrl(11, 0n, 1 | 2 | 4); // enable + byte-exact verify + template_only
  const reqFlags = baseFlags | REUSE_FLAG;

  // Pass 0: record at base 0
  for (const s of SHAPES) {
    const r = c.compileOne(BASES[0], s.bytes, reqFlags, s.p2 ?? null);
    assert(r.status === 0 && r.result, `${label}/${s.name} cold compile failed: status=${r.status}`);
  }
  const recCount = c.stat(24);
  const wire = c.exportTplWire();
  assert(recCount === SHAPES.length, `${label}: expected all ${SHAPES.length} shapes recorded, got ${recCount} (decl=${c.stat(25)})`);
  assert(wire.length > 40, `${label}: empty wire`);

  // Passes 1 & 2: verify 100% byte-exact across displaced ASLR bases (>4GiB)
  for (let p = 1; p < BASES.length; ++p) {
    for (const s of SHAPES) {
      const r = c.compileOne(BASES[p], s.bytes, reqFlags, s.p2 ?? null);
      assert(r.status === 0 && r.result, `${label}/${s.name} base${p} failed: status=${r.status}`);
    }
  }
  const hits = c.stat(22);
  const vex = c.stat(27);
  const vmis = c.stat(28);
  const peeks = c.stat(31);
  const wantHits = SHAPES.length * (BASES.length - 1);
  assert.equal(c.getTraps(), 0, `${label} trapped`);
  assert.equal(hits, wantHits, `${label}: expected ${wantHits} hits, got ${hits}`);
  assert.equal(vex, wantHits, `${label}: expected ${wantHits} exact verifies, got ${vex}`);
  assert.equal(vmis, 0, `${label}: byte mismatch ${vmis}`);
  assert(peeks >= BASES.length - 1, `${label}: expected P2-peek >= ${BASES.length - 1}, got ${peeks}`);

  // Negative 1: mutated P2 bytes must miss cleanly (zero false hits, zero mismatches)
  const p2Shape = SHAPES[SHAPES.length - 1];
  const prevHits = c.stat(22);
  const mutR = c.compileOne(0x40000000n, p2Shape.bytes, reqFlags, P2_RET8);
  assert(mutR.status === 0 && mutR.result, `${label}: mutated P2 compile failed`);
  assert.equal(c.stat(22), prevHits, `${label}: mutated P2 MUST miss template cache`);
  assert.equal(c.stat(28), 0, `${label}: mutated P2 mismatch`);

  // Cross-instance import & byte-exact verify at a 4th ASLR base
  const ic = makeCompiler(reuseMod);
  ic.ctrl(0, 1n, 256);
  ic.ctrl(2, 0n, 0);
  ic.ctrl(10, 0n, 1);
  ic.ctrl(11, 0n, 1 | 2 | 4);
  assert(ic.importTplWire(wire), `${label}: xinst import failed (rej=${ic.stat(30)})`);
  for (const s of SHAPES) {
    const r = ic.compileOne(0x600043210000n, s.bytes, reqFlags, s.p2 ?? null);
    assert(r.status === 0 && r.result, `${label}: xinst ${s.name} failed`);
  }
  assert.equal(ic.stat(22), SHAPES.length, `${label}: xinst hits != ${SHAPES.length}`);
  assert.equal(ic.stat(27), SHAPES.length, `${label}: xinst verify != ${SHAPES.length}`);
  assert.equal(ic.stat(28), 0, `${label}: xinst verify mismatch`);

  // Negative 2: corrupt 1 byte inside first reloc slot of wire (re-signed) -> rej=19
  const wDv = new DataView(wire.buffer, wire.byteOffset, wire.byteLength);
  const wVer = wDv.getUint32(8, true);
  let off = 40;
  if (wVer === 2) {
    const pc = wDv.getUint32(off, true); off += 4;
    for (let p = 0; p < pc; ++p) {
      const pl = wDv.getUint32(off, true); off += 4 + pl;
    }
  }
  let checkedBadReloc = false;
  for (let i = 0; i < recCount; ++i) {
    const p1Len = wDv.getUint32(off + 72, true);
    const p2Len = wDv.getUint32(off + 76, true);
    const wLen = wDv.getUint32(off + 80, true);
    const rCnt = wDv.getUint32(off + 84, true);
    const mCnt = wDv.getUint32(off + 88, true);
    const wOff = wVer === 2
        ? (off + 124 + 8 + (p2Len > 0 ? 8 : 0))
        : (off + 124 + p1Len + p2Len);
    if (rCnt > 0) {
      const rModOff = wDv.getUint32(wOff + wLen, true);
      const bad = Uint8Array.from(wire);
      bad[wOff + rModOff] ^= 0x01;
      new DataView(bad.buffer).setBigUint64(32, fnv64(bad.subarray(40)), true);
      const bc = makeCompiler(reuseMod);
      bc.ctrl(0, 1n, 256);
      bc.ctrl(2, 0n, 0);
      bc.ctrl(10, 0n, 1);
      bc.ctrl(11, 0n, 1 | 4);
      assert(!bc.importTplWire(bad) && bc.stat(30) === 19, `${label}: bad reloc slot must reject with 19, got ${bc.stat(30)}`);
      checkedBadReloc = true;
      break;
    }
    off = wOff + wLen + rCnt * 12 + mCnt * 4;
  }
  assert(checkedBadReloc, `${label}: expected at least 1 reloc slot in wire`);

  return { label, recorded: recCount, hits, vex, vmis, peeks, wireBytes: wire.length };
}

const r32 = runMode('mem32', BASE_FLAGS_MEM32);
const r64 = runMode('mem64', BASE_FLAGS_MEM64);
console.log(`[PASS] Z3 W502k PcRelInvariants: mem32=${JSON.stringify(r32)} mem64=${JSON.stringify(r64)} mut_p2_reject=1 bad_reloc_rej=19 traps=0`);
