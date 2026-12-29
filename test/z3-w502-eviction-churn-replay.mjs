// SPDX-License-Identifier: MIT
// Z3 W502 Diagnostic & Regression: heavy eviction-churn replay + strict
// pilot.marker callback counting on ON and VERIFY across real x86-64 dynamic
// ELF functions (including 960B / 64-insn blocks and 2-page BRANCH_PAGE hits).
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import crypto from 'node:crypto';
import fs from 'node:fs';

const [reusePath] = process.argv.slice(2);
assert(reusePath, 'usage: node test/z3-w502-eviction-churn-replay.mjs <reuse-compiler.wasm>');

const reuseMod = new WebAssembly.Module(fs.readFileSync(reusePath));
const BASE_FLAGS = 2 | 0x100 | 0x400 | 0x1000 | 0x8000 | 0x01000000;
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
  let curPc = 0n, curBytes = null, curFlags = 0, curResult = null, markerCount = 0;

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
          total += Number(n);
        }
        return BigInt(total);
      }
      case 245: {
        const text = new TextEncoder().encode('wafex-z3w502\0');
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
      case 222: return memory.grow(BigInt(Math.ceil(b / 65536))) * 65536n;
      case 215: return 0n;
      case 64: return BigInt(c);
      case 48: case 123: case 167: case 226: case 233: return -38n;
      default: throw new Error('unexpected compiler syscall ' + number);
    }
  }
  const imports = {
    env: { memory },
    linux: { syscall, get_thread_area: () => thread },
    linux_user_poll: { poll_needed: () => 0 },
    pilot: {
      marker() { ++markerCount; },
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
  const e = new WebAssembly.Instance(mod, imports).exports;
  const args = dv().getBigUint64(Number(e.__wasm_process_args.value), true);
  syscall(245, args, 262144n);
  e.__init_libc(dv().getBigUint64(Number(args) + 24, true), dv().getBigUint64(Number(args) + 32, true));
  e.__libc_start_init();
  e.__wasm_call_ctors();

  const ctrl = (op, arg0 = 0n, arg1 = 0) => e.WafexFrontendReuseControl(op, BigInt(arg0), arg1 >>> 0);
  const bp = (op, arg0 = 0n, arg1 = 0) => e.WafexBranchPageControl(op, BigInt(arg0), arg1 >>> 0);
  const stat = idx => Number(ctrl(1, 0n, idx));

  function compileSlice(pc, bytes, flags, getPage2) {
    curPc = BigInt(pc);
    curBytes = bytes;
    curFlags = flags >>> 0;
    curResult = null;
    markerCount = 0;
    let status = e.WafexCompileSnapshot(0x4d430001);
    let p2Staged = false;
    if (status === 5 && getPage2) {
      const reqP2 = bp(0, 0n, 0);
      const p2Bytes = getPage2(reqP2);
      if (p2Bytes && p2Bytes.length > 0) {
        const ptr = bp(1, reqP2, p2Bytes.length);
        if (ptr !== 0n) {
          u8(ptr, p2Bytes.length).set(p2Bytes);
          curResult = null;
          markerCount = 0;
          status = e.WafexCompileSnapshot(0x4d430001);
          p2Staged = true;
        }
      }
    }
    return { status, result: curResult, markers: markerCount, p2Staged };
  }

  function getStats() {
    const names = ['lookups', 'hits', 'misses', 'skipped', 'decodes', 'recorded', 'record_rejects',
      'size', 'evictions', 'verify_exact', 'verify_mismatch', 'imported', 'import_failed',
      'wire_bytes', 'inv_ok', 'p2_skips', 'verify_p2_aborts', 'status5_aborts',
      'p1_hits', 'p2_hits', 'p2_recorded', 'p2_peek_hits'];
    const o = {};
    names.forEach((k, i) => { o[k] = stat(i); });
    return o;
  }

  return { ctrl, compileSlice, getStats };
}

function parseExecSegments(elfPath) {
  const buf = fs.readFileSync(elfPath);
  if (!buf.subarray(0, 4).equals(Buffer.from([0x7f, 0x45, 0x4c, 0x46]))) return null;
  const phoff = Number(buf.readBigUInt64LE(32));
  const phentsize = buf.readUInt16LE(54);
  const phnum = buf.readUInt16LE(56);
  const segs = [];
  for (let i = 0; i < phnum; ++i) {
    const off = phoff + i * phentsize;
    if (buf.readUInt32LE(off) === 1 && (buf.readUInt32LE(off + 4) & 1)) {
      const pOffset = Number(buf.readBigUInt64LE(off + 8));
      const pVaddr = Number(buf.readBigUInt64LE(off + 16));
      const pFilesz = Number(buf.readBigUInt64LE(off + 32));
      if (pFilesz > 0 && pOffset + pFilesz <= buf.length) segs.push({ pOffset, pVaddr, pFilesz });
    }
  }
  return segs.length ? { buf, segs } : null;
}

function extractFuncs(elfPath, label, limit) {
  let parsed;
  try { parsed = parseExecSegments(elfPath); } catch { return []; }
  if (!parsed) return [];
  const { buf, segs } = parsed;
  let out = '';
  try { out = execFileSync('readelf', ['-sW', elfPath], { encoding: 'utf8', maxBuffer: 64 << 20 }); } catch { return []; }
  const seen = new Set();
  const funcs = [];
  for (const line of out.split('\n')) {
    const m = /^\s*\d+:\s+([0-9a-fA-F]+)\s+(\d+)\s+FUNC\s+\S+\s+\S+\s+\d+\s+/.exec(line);
    if (!m) continue;
    const vaddr = parseInt(m[1], 16);
    const sz = parseInt(m[2], 10);
    if (vaddr === 0 || sz < 8 || seen.has(vaddr)) continue;
    const seg = segs.find(s => vaddr >= s.pVaddr && vaddr < s.pVaddr + s.pFilesz);
    if (!seg) continue;
    seen.add(vaddr);
    const relOff = vaddr - seg.pVaddr;
    const fileOff = seg.pOffset + relOff;
    const pageRem = 4096 - (vaddr & 4095);
    const avail = Math.min(960, pageRem, seg.pFilesz - relOff);
    if (avail < 8) continue;
    funcs.push({ label, vaddr, seg, buf, slice: buf.subarray(fileOff, fileOff + avail) });
    if (funcs.length >= limit) break;
  }
  return funcs;
}

const elfSet = new Set(['/usr/bin/python3']);
try {
  const ldd = execFileSync('ldd', ['/usr/bin/python3'], { encoding: 'utf8' });
  for (const line of ldd.split('\n')) {
    const m = /=>\s+(\/\S+)\s+\(0x/.exec(line) || /^\s+(\/\S*ld-linux\S+)\s+\(0x/.exec(line);
    if (m) elfSet.add(m[1]);
  }
} catch {}
for (const p of ['/usr/lib/x86_64-linux-gnu/libstdc++.so.6', '/usr/lib/x86_64-linux-gnu/libcrypto.so.3',
                 '/usr/lib/x86_64-linux-gnu/libssl.so.3', '/usr/lib/x86_64-linux-gnu/libm.so.6']) {
  if (fs.existsSync(p)) elfSet.add(p);
}

const allFuncs = [];
for (const p of elfSet) {
  allFuncs.push(...extractFuncs(p, p, 1200));
  if (allFuncs.length >= 4200) break;
}
console.log(`[Z3-W502-DIAG] corpus_funcs=${allFuncs.length} elfs=${elfSet.size}`);

function runPass(label, { verify, cap }) {
  const c = makeCompiler(reuseMod);
  c.ctrl(0, 1n, cap);
  c.ctrl(2, 0n, verify ? 1 : 0);
  c.ctrl(10, 0n, 1);
  const biases = new Map();
  let nextBias = 0x7fff10000000n;
  for (const p of elfSet) { biases.set(p, nextBias); nextBias += 0x01000000n; }
  let traps = 0, markerMismatches = 0, compiled = 0, firstTrap = null, firstMarker = null;
  const maxRun = verify ? Math.min(allFuncs.length, 600) : allFuncs.length;
  // Pass 1 + Pass 2 (with displaced 4KiB-aligned bases!) to drive heavy churn AND hits.
  for (let pass = 0; pass < 2; ++pass) {
    const passShift = BigInt(pass) * 0x10000000n;
    for (let i = 0; i < maxRun; ++i) {
      const f = allFuncs[i];
      const bias = biases.get(f.label) + passShift;
      const pc = bias + BigInt(f.vaddr);
      try {
        const r = c.compileSlice(pc, f.slice, BASE_FLAGS | REUSE_FLAG, reqP2 => {
          const p2Vaddr = Number(reqP2 - bias);
          if (p2Vaddr >= f.seg.pVaddr && p2Vaddr < f.seg.pVaddr + f.seg.pFilesz) {
            const off = f.seg.pOffset + (p2Vaddr - f.seg.pVaddr);
            const len = Math.min(4096, f.seg.pFilesz - (p2Vaddr - f.seg.pVaddr));
            return f.buf.subarray(off, off + len);
          }
          return null;
        });
        if (r.status === 0 && r.result) {
          ++compiled;
          if (r.markers !== r.result.decoded) {
            ++markerMismatches;
            if (!firstMarker) {
              firstMarker = { pass, i, pc: `0x${pc.toString(16)}`, size: f.slice.length, p2: r.p2Staged, markers: r.markers, decoded: r.result.decoded };
            }
          }
        }
      } catch (err) {
        ++traps;
        if (!firstTrap) {
          firstTrap = { pass, i, pc: `0x${pc.toString(16)}`, size: f.slice.length, msg: String(err), stack: err?.stack };
        }
        if (traps >= 3) break;
      }
    }
    if (traps >= 3) break;
  }
  const st = c.getStats();
  console.log(`[Z3-W502-DIAG] label=${label} compiled=${compiled} traps=${traps} marker_mismatches=${markerMismatches} stats=${JSON.stringify(st)}`);
  if (firstTrap) console.log(`[Z3-W502-FIRST-TRAP] ${JSON.stringify(firstTrap)}`);
  if (firstMarker) console.log(`[Z3-W502-FIRST-MARKER] ${JSON.stringify(firstMarker)}`);
  return { traps, markerMismatches, st };
}

runPass('on_churn_cap2048', { verify: false, cap: 2048 });
runPass('verify_markers', { verify: true, cap: 4096 });
