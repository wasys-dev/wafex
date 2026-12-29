// SPDX-License-Identifier: MIT
// Z3 W500: Opt-in cross-ASLR / cross-instance frontend reuse inside the real
// wasm64 snapshot compiler (reuse-compiler.wasm) on REAL dynamic ELF
// /usr/bin/python3 + PT_INTERP loader + libc.so.6 slices under linked
// multiblock JIT flags (mode=2 | TAIL_CHAINING | HOIST_FASTMEM | MULTIBLOCK |
// BRANCH_PAGE). Stock compiler.wasm is asserted untouched (no reuse export).
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import crypto from 'node:crypto';
import fs from 'node:fs';
import { performance } from 'node:perf_hooks';

const [normalPath, reusePath] = process.argv.slice(2);
assert(normalPath && reusePath, 'usage: node test/z3-snapshot-dyn-python-reuse.mjs <compiler.wasm> <reuse-compiler.wasm>');

const normalMod = new WebAssembly.Module(fs.readFileSync(normalPath));
const reuseMod = new WebAssembly.Module(fs.readFileSync(reusePath));
assert(!WebAssembly.Module.exports(normalMod).some(e => e.name === 'WafexFrontendReuseControl'),
  'stock compiler.wasm must NOT export WafexFrontendReuseControl');
assert(WebAssembly.Module.exports(reuseMod).some(e => e.name === 'WafexFrontendReuseControl'),
  'reuse-compiler.wasm missing WafexFrontendReuseControl');

const BASE_FLAGS = 2 | 0x100 | 0x400 | 0x1000 | 0x8000 | 0x01000000;
const REUSE_FLAG = 0x04000000;
const INLINE_TLB_FLAG = 0x2000;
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
  function reserveCompilerMap(length) {
    const begin = memory.buffer.byteLength;
    const end = begin + Math.ceil(length / 65536) * 65536;
    assert(Number.isSafeInteger(end));
    if (e && typeof e.__wasm_brk_update === 'function') {
      assert.equal(e.__wasm_brk_update(BigInt(end)), BigInt(end), 'cannot reserve compiler mapping');
    } else {
      memory.grow(BigInt(Math.ceil(length / 65536)));
    }
    assert(memory.buffer.byteLength >= end);
    return BigInt(begin);
  }
  const mappings = new Map();
  let curPc = 0n, curBytes = null, curFlags = 0, curResult = null, received = false;

  function syscall(number, ...args) {
    const [a, b, c, d, e] = args.map(Number);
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
        const text = new TextEncoder().encode('wafex-z3w500\0');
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
      case 222: {
        const p = reserveCompilerMap(b);
        mappings.set(p, b);
        return p;
      }
      case 215: mappings.delete(args[0]); return 0n;
      case 64: process.stderr.write(Buffer.from(u8(b, c))); return BigInt(c);
      case 48: case 123: case 167: case 226: case 233: return -38n;
      default: throw new Error('unexpected compiler syscall ' + number);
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
        received = true;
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

  function compileSlice(pc, bytes, flags, getPage2, mutP2Map = null, idx = -1, p2SpanOut = null) {
    curPc = BigInt(pc);
    curBytes = bytes;
    curFlags = flags >>> 0;
    curResult = null;
    received = false;
    let status = e.WafexCompileSnapshot(0x4d430001);
    let p2Staged = false;
    if (status === 5 && getPage2) {
      const reqP2 = bp(0, 0n, 0);
      let p2Bytes = getPage2(reqP2);
      if (p2Bytes && p2Bytes.length > 0) {
        if (mutP2Map && mutP2Map.has(idx)) {
          p2Bytes = Uint8Array.from(p2Bytes);
          const off = mutP2Map.get(idx);
          if (off >= 0 && off < p2Bytes.length) p2Bytes[off] ^= 0x01;
        }
        const ptr = bp(1, reqP2, p2Bytes.length);
        if (ptr !== 0n) {
          u8(ptr, p2Bytes.length).set(p2Bytes);
          curResult = null;
          received = false;
          status = e.WafexCompileSnapshot(0x4d430001);
          p2Staged = true;
          if (p2SpanOut && status === 0) {
            const packed = bp(3, 0n, 0);
            const minOff = Number((packed >> 32n) & 0xffffffffn);
            const spanLen = Number(packed & 0xffffffffn);
            if (spanLen > 0) p2SpanOut.set(idx, minOff);
          }
        }
      }
    }
    return { status, result: curResult, p2Staged };
  }

  function exportWire() {
    const len = Number(ctrl(5));
    if (len <= 0) return new Uint8Array(0);
    const ptr = ctrl(6);
    return Uint8Array.from(u8(ptr, len));
  }

  function importWire(wire) {
    const ptr = ctrl(7, 0n, wire.length);
    if (ptr === 0n) return false;
    u8(ptr, wire.length).set(wire);
    return ctrl(8) === 1n;
  }

  function exportTplWire() {
    const len = Number(ctrl(12));
    if (len <= 0) return new Uint8Array(0);
    const ptr = ctrl(13);
    return Uint8Array.from(u8(ptr, len));
  }

  function importTplWire(wire) {
    const ptr = ctrl(14, 0n, wire.length);
    if (ptr === 0n) return false;
    u8(ptr, wire.length).set(wire);
    return ctrl(15) === 1n;
  }

  function getStats() {
    const names = ['lookups', 'hits', 'misses', 'skipped', 'decodes', 'recorded', 'record_rejects',
      'size', 'evictions', 'verify_exact', 'verify_mismatch', 'imported', 'import_failed',
      'wire_bytes', 'inv_ok', 'p2_skips', 'verify_p2_aborts', 'status5_aborts',
      'p1_hits', 'p2_hits', 'p2_recorded', 'p2_peek_hits',
      'tpl_hits', 'tpl_misses', 'tpl_recorded', 'tpl_declines',
      'codegen_saved', 'tpl_verify_exact', 'tpl_verify_mismatch', 'tpl_evictions', 'tpl_imp_rej', 'tpl_p2_peeks'];
    const o = {};
    names.forEach((k, i) => { o[k] = stat(i); });
    const rej = {};
    for (let r = 0; r < 14; ++r) {
      const c = Number(ctrl(9, 0n, r));
      if (c > 0) rej[`r${r}`] = c;
    }
    o.rej = rej;
    const tplDecl = {};
    for (let d = 0; d < 8; ++d) {
      const c = Number(ctrl(9, 1n, d));
      if (c > 0) tplDecl[`d${d}`] = c;
    }
    o.tplDecl = tplDecl;
    const d0Sub = {};
    for (let s = 0; s < 5; ++s) {
      const c = Number(ctrl(9, 2n, s));
      if (c > 0) d0Sub[`s${s}`] = c;
    }
    o.tplD0Sub = d0Sub;
    return o;
  }

  return { e, ctrl, stat, compileSlice, exportWire, importWire, exportTplWire, importTplWire, getStats };
}

function parseExecSegments(elfPath) {
  const buf = fs.readFileSync(elfPath);
  assert(buf.subarray(0, 4).equals(Buffer.from([0x7f, 0x45, 0x4c, 0x46])), `${elfPath} not ELF`);
  const phoff = Number(buf.readBigUInt64LE(32));
  const phentsize = buf.readUInt16LE(54);
  const phnum = buf.readUInt16LE(56);
  const segs = [];
  for (let i = 0; i < phnum; ++i) {
    const off = phoff + i * phentsize;
    const pType = buf.readUInt32LE(off);
    const pFlags = buf.readUInt32LE(off + 4);
    if (pType === 1 && (pFlags & 1)) {
      const pOffset = Number(buf.readBigUInt64LE(off + 8));
      const pVaddr = Number(buf.readBigUInt64LE(off + 16));
      const pFilesz = Number(buf.readBigUInt64LE(off + 32));
      if (pFilesz > 0 && pOffset + pFilesz <= buf.length) {
        segs.push({ pOffset, pVaddr, pFilesz });
      }
    }
  }
  return { buf, segs };
}

function extractFuncs(elfPath, label, limit) {
  const { buf, segs } = parseExecSegments(elfPath);
  let out = '';
  try {
    out = execFileSync('readelf', ['-sW', elfPath], { encoding: 'utf8', maxBuffer: 64 << 20 });
  } catch {
    return [];
  }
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
    const avail = Math.min(pageRem, seg.pFilesz - relOff);
    if (avail < 8) continue;
    funcs.push({ label, vaddr, pageOff: vaddr & 4095, seg, buf, slice: buf.subarray(fileOff, fileOff + avail) });
    if (funcs.length >= limit) break;
  }
  return funcs;
}

function discoverDynamicPythonModules() {
  const py = '/usr/bin/python3';
  const mods = [{ label: 'python3', path: py, limit: 200 }];
  const ldd = execFileSync('ldd', [py], { encoding: 'utf8' });
  for (const line of ldd.split('\n')) {
    const m = /=>\s+(\/\S+)\s+\(0x/.exec(line) || /^\s+(\/\S*ld-linux\S+)\s+\(0x/.exec(line);
    if (!m) continue;
    const p = m[1];
    if (/ld-linux/.test(p)) mods.push({ label: 'ld-linux', path: p, limit: 120 });
    else if (/libpython/.test(p)) mods.push({ label: 'libpython', path: p, limit: 160 });
    else if (/libc\.so/.test(p)) mods.push({ label: 'libc', path: p, limit: 140 });
  }
  return mods;
}

const usedBias = new Set();
function freshBias() {
  for (;;) {
    const b = BigInt(crypto.randomInt(0x10000, 0x3f000)) * 0x1000n;
    if (!usedBias.has(b)) { usedBias.add(b); return b; }
  }
}

const modSpecs = discoverDynamicPythonModules();
const allFuncs = [];
const perModCount = {};
for (const ms of modSpecs) {
  const f = extractFuncs(ms.path, ms.label, ms.limit);
  perModCount[ms.label] = f.length;
  allFuncs.push(...f);
}
assert(allFuncs.length >= 200, `expected >= 200 dynamic-ELF Python funcs, got ${allFuncs.length}`);

function runLaunch(label, { useReuse, flags = BASE_FLAGS, epoch = 1n, cap = 4096, write = false, verify = false,
  allowSyscall = true, wire = null, mutateCount = 0, mutP2Map = null, recordP2Spans = false, invalLabel = null }) {
  const c = makeCompiler(reuseMod);
  let importedOk = true;
  let importMs = 0;
  if (useReuse) {
    c.ctrl(0, epoch, cap);
    c.ctrl(2, 0n, (verify ? 1 : 0) | (write ? 0 : 2));
    c.ctrl(10, 0n, allowSyscall ? 1 : 0);
    if (wire) {
      const ti0 = performance.now();
      importedOk = c.importWire(wire);
      importMs = performance.now() - ti0;
    }
  }
  const biases = new Map();
  for (const ms of modSpecs) biases.set(ms.label, freshBias());
  let invalRemoved = 0;
  if (invalLabel && useReuse) {
    const base = biases.get(invalLabel);
    invalRemoved = Number(c.ctrl(3, base, 0));
  }
  let compiled = 0, failed = 0, p2Staged = 0, status5 = 0;
  const p2Spans = recordP2Spans ? new Map() : null;
  const t0 = performance.now();
  const reqFlags = useReuse ? (flags | REUSE_FLAG) : flags;
  for (let i = 0; i < allFuncs.length; ++i) {
    const f = allFuncs[i];
    const bias = biases.get(f.label);
    const pc = bias + BigInt(f.vaddr);
    let bytes = f.slice;
    if (i < mutateCount) {
      bytes = Uint8Array.from(bytes);
      bytes[0] = bytes[0] === 0x90 ? 0xcc : 0x90;
      if (bytes.length > 1) bytes[1] ^= 0x01;
    }
    const r = c.compileSlice(pc, bytes, reqFlags, reqP2 => {
      const p2Vaddr = Number(reqP2 - bias);
      if (p2Vaddr >= f.seg.pVaddr && p2Vaddr < f.seg.pVaddr + f.seg.pFilesz) {
        const off = f.seg.pOffset + (p2Vaddr - f.seg.pVaddr);
        const len = Math.min(4096, f.seg.pFilesz - (p2Vaddr - f.seg.pVaddr));
        return f.buf.subarray(off, off + len);
      }
      return null;
    }, mutP2Map, i, p2Spans);
    if (r.p2Staged) ++p2Staged;
    if (r.status === 0 && r.result) ++compiled;
    else { ++failed; if (r.status === 5) ++status5; }
  }
  const wallMs = performance.now() - t0;
  const outWire = (useReuse && write) ? c.exportWire() : new Uint8Array(0);
  const st = c.getStats();
  console.log(`[Z3-W501-RUN] label=${label} compiled=${compiled} failed=${failed} status5=${status5} p2_staged=${p2Staged} ` +
    `wall_ms=${wallMs.toFixed(2)} import_ms=${importMs.toFixed(3)} imported_ok=${importedOk ? 1 : 0} ` +
    `lookups=${st.lookups} hits=${st.hits} p1_hits=${st.p1_hits} p2_hits=${st.p2_hits} p2_peek=${st.p2_peek_hits} ` +
    `misses=${st.misses} skipped=${st.skipped} p2_skips=${st.p2_skips} ` +
    `decodes=${st.decodes} recorded=${st.recorded} p2_rec=${st.p2_recorded} record_rejects=${st.record_rejects} ` +
    `status5_aborts=${st.status5_aborts} verify_p2_aborts=${st.verify_p2_aborts} ` +
    `imported=${st.imported} import_failed=${st.import_failed} wire_bytes=${outWire.length} ` +
    `size=${st.size} evictions=${st.evictions} verify_exact=${st.verify_exact} verify_mismatch=${st.verify_mismatch} ` +
    `inv_ok=${st.inv_ok} inval_removed=${invalRemoved} rej=${JSON.stringify(st.rej)}`);
  return { compiled, failed, p2Staged, wallMs, importMs, importedOk, wire: outWire, st, biases, p2Spans };
}

runLaunch('warmup', { useReuse: false });
const off1 = runLaunch('off1', { useReuse: false });
const off2 = runLaunch('off2', { useReuse: false });
const off3 = runLaunch('off3', { useReuse: false });
const off = {
  compiled: off1.compiled,
  wallMs: (off1.wallMs + off2.wallMs + off3.wallMs) / 3,
  p2Staged: off1.p2Staged,
  st: off1.st,
};
const coldNoSys = runLaunch('cold_no_syscall', { useReuse: true, write: true, allowSyscall: false });
const cold = runLaunch('cold', { useReuse: true, write: true, allowSyscall: true, recordP2Spans: true });
const on1 = runLaunch('on1', { useReuse: true, wire: cold.wire, allowSyscall: true });
const on2 = runLaunch('on2', { useReuse: true, wire: cold.wire, allowSyscall: true });
const on3 = runLaunch('on3', { useReuse: true, wire: cold.wire, allowSyscall: true });
const verify = runLaunch('verify', { useReuse: true, wire: cold.wire, verify: true, allowSyscall: true });
const cap = runLaunch('cap64', { useReuse: true, wire: cold.wire, cap: 64, allowSyscall: true });
const mut = runLaunch('mut16', { useReuse: true, wire: cold.wire, verify: true, mutateCount: 16, allowSyscall: true });
const mutP2 = runLaunch('mut_p2', { useReuse: true, wire: cold.wire, verify: true, mutP2Map: cold.p2Spans, allowSyscall: true });
const provEpoch = runLaunch('prov_epoch', { useReuse: true, wire: cold.wire, epoch: 2n, allowSyscall: true });
const provOpt = runLaunch('prov_opt_tlb', { useReuse: true, wire: cold.wire, flags: BASE_FLAGS | INLINE_TLB_FLAG, allowSyscall: true });
const inval = runLaunch('inval_all', { useReuse: true, wire: cold.wire, invalLabel: 'python3', allowSyscall: true });
const tampered = Uint8Array.from(cold.wire);
if (tampered.length > 0) tampered[tampered.length >> 1] ^= 0x01;
const tamper = runLaunch('tamper', { useReuse: true, wire: tampered, allowSyscall: true });

for (const onRun of [on1, on2, on3]) {
  for (const ms of modSpecs) {
    const bc = cold.biases.get(ms.label);
    const bo = onRun.biases.get(ms.label);
    assert(bo !== bc && ((bo - bc) & 4095n) === 0n,
      `module ${ms.label} must use displaced 4KiB-aligned ASLR base preserving page offset`);
  }
}

assert.equal(off.st.lookups, 0, 'default OFF must do zero lookups');
assert.equal(off.st.hits, 0, 'default OFF must have zero hits');
assert(cold.wire.length > 0 && cold.st.recorded > 0, 'cold must export non-empty wire');
assert(cold.st.p2_recorded > 0, `expected p2_recorded > 0, got ${cold.st.p2_recorded}`);
for (const r of [on1, on2, on3]) {
  assert(r.importedOk && r.st.hits > 0 && r.st.p1_hits > 0 && r.st.p2_hits > 0 && r.st.inv_ok === 1,
    'on run must reuse both P1 and P2 entries cleanly');
  assert.equal(r.st.hits, r.st.p1_hits + r.st.p2_hits, 'hits must equal p1_hits + p2_hits');
  assert(r.st.decodes <= 16, `expected minimal residual decodes on warm run, got ${r.st.decodes}`);
  assert(r.st.decodes + r.st.status5_aborts <= r.st.misses, 'decodes + status5_aborts must not exceed misses');
  assert.equal(r.p2Staged, off.p2Staged, 'p2_staged must match off baseline exactly');
}
assert(verify.st.hits > 0 && verify.st.verify_exact === verify.st.hits && verify.st.verify_mismatch === 0 &&
  verify.st.verify_p2_aborts === 0,
  `verify mismatch: exact=${verify.st.verify_exact} vp2=${verify.st.verify_p2_aborts} hits=${verify.st.hits} mis=${verify.st.verify_mismatch}`);
assert(cap.st.size <= 64 && cap.st.evictions > 0 && cap.st.inv_ok === 1, 'cap must stay bounded with evictions');
assert(mut.st.misses >= 16 && mut.st.verify_mismatch === 0, 'mut must reject changed P1 bytes cleanly');
const p2MutMisses = Math.max(0, verify.st.p2_hits - mutP2.st.p2_hits);
assert(p2MutMisses > 0 && p2MutMisses >= cold.p2Spans.size && mutP2.st.verify_mismatch === 0,
  `mut_p2 must reject mutated P2 bytes: p2_hits=${mutP2.st.p2_hits} verify_p2=${verify.st.p2_hits} p2_mut_misses=${p2MutMisses} p2_spans=${cold.p2Spans.size} mis=${mutP2.st.verify_mismatch}`);
assert.equal(provEpoch.st.hits, 0, 'prov_epoch must get zero hits');
assert.equal(provOpt.st.hits, 0, 'prov_opt must get zero hits');
assert.equal(inval.st.hits, 0, 'inval_all must get zero stale hits');
assert(!tamper.importedOk && tamper.st.import_failed === 1 && tamper.st.hits === 0, 'tamper must fail closed');

const avg = (arr, f) => arr.reduce((s, x) => s + f(x), 0) / arr.length;
const onHits = avg([on1, on2, on3], r => r.st.hits);
const onP1Hits = avg([on1, on2, on3], r => r.st.p1_hits);
const onP2Hits = avg([on1, on2, on3], r => r.st.p2_hits);
const onP2Peek = avg([on1, on2, on3], r => r.st.p2_peek_hits);
const onDecodes = avg([on1, on2, on3], r => r.st.decodes);
const onWall = avg([on1, on2, on3], r => r.wallMs);
const onImp = avg([on1, on2, on3], r => r.importMs);
const savedPct = allFuncs.length > 0 ? (100 * onHits) / allFuncs.length : 0;
const wallSavedPct = off.wallMs > 0 ? (100 * (off.wallMs - onWall)) / off.wallMs : 0;

console.log(`[PASS] Z3 W501 SnapshotDynPythonHasPage2Reuse: modules=${JSON.stringify(perModCount)} funcs=${allFuncs.length} ` +
  `compiled=${off.compiled} default_off_zero_work=1 linked_mb_flags=0x${BASE_FLAGS.toString(16)} ` +
  `cold_no_sys_rec=${coldNoSys.st.recorded} cold_no_sys_rej=${coldNoSys.st.record_rejects} ` +
  `cold_recorded=${cold.st.recorded} cold_p2_recorded=${cold.st.p2_recorded} cold_record_rejects=${cold.st.record_rejects} ` +
  `cold_wire_bytes=${cold.wire.length} different_pc_same_page_off_hits=${onHits.toFixed(1)} ` +
  `p1_hits=${onP1Hits.toFixed(1)} p2_hits=${onP2Hits.toFixed(1)} p2_peek_hits=${onP2Peek.toFixed(1)} ` +
  `on_decodes=${onDecodes.toFixed(1)} frontend_saved_pct=${savedPct.toFixed(1)} ` +
  `off_wall_ms=${off.wallMs.toFixed(2)} on_wall_ms=${onWall.toFixed(2)} wall_saved_pct=${wallSavedPct.toFixed(1)} ` +
  `on_import_ms=${onImp.toFixed(3)} verify=${verify.st.verify_exact}/${verify.st.hits} ` +
  `cap_size=${cap.st.size} cap_evictions=${cap.st.evictions} mut_misses=${mut.st.misses} p2_mut_misses=${p2MutMisses} ` +
  `prov_epoch_hits=${provEpoch.st.hits} prov_opt_hits=${provOpt.st.hits} inval_hits=${inval.st.hits} ` +
  `tamper_import_failed=${tamper.st.import_failed} tamper_hits=${tamper.st.hits} cold_rej=${JSON.stringify(cold.st.rej)}`);

// Z3 W502c: Measure pure explicit-relocation Wasm template reuse (op=11, mode=1|4)
// across displaced 4KiB-aligned ASLR bases on the exact same 361-func dynamic Python suite.
{
  const tc = makeCompiler(reuseMod);
  tc.ctrl(0, 1n, 4096);
  tc.ctrl(2, 0n, 0);
  tc.ctrl(10, 0n, 1);
  tc.ctrl(11, 0n, 1 | 4); // enable + template_only (skip FE reuse completely)
  const reqFlags = BASE_FLAGS | REUSE_FLAG;
  function runTplPass(label, { verify = false, mutateCount = 0, mutateTailCount = 0, invalidate = false, diagRec = false }) {
    tc.ctrl(11, 0n, 1 | (verify ? 2 : 0) | 4);
    if (invalidate) tc.ctrl(3, 0n, 0);
    const biases = new Map();
    for (const ms of modSpecs) biases.set(ms.label, freshBias());
    const before = tc.getStats();
    let compiled = 0, failed = 0;
    const recDiag = [];
    const t0 = performance.now();
    for (let i = 0; i < allFuncs.length; ++i) {
      const f = allFuncs[i];
      const bias = biases.get(f.label);
      const pc = bias + BigInt(f.vaddr);
      let bytes = f.slice;
      if (i < mutateCount) {
        bytes = Uint8Array.from(bytes);
        bytes[0] = bytes[0] === 0x90 ? 0xcc : 0x90;
        if (bytes.length > 1) bytes[1] ^= 0x01;
      } else if (i < mutateCount + mutateTailCount && bytes.length > 0) {
        bytes = Uint8Array.from(bytes);
        bytes[bytes.length - 1] ^= 0x01;
      }
      const prevRec = diagRec ? tc.stat(24) : 0;
      const r = tc.compileSlice(pc, bytes, reqFlags, reqP2 => {
        const p2Vaddr = Number(reqP2 - bias);
        if (p2Vaddr >= f.seg.pVaddr && p2Vaddr < f.seg.pVaddr + f.seg.pFilesz) {
          const off = f.seg.pOffset + (p2Vaddr - f.seg.pVaddr);
          const len = Math.min(4096, f.seg.pFilesz - (p2Vaddr - f.seg.pVaddr));
          return f.buf.subarray(off, off + len);
        }
        return null;
      }, null, i, null);
      if (diagRec && tc.stat(24) > prevRec && recDiag.length < 12) {
        recDiag.push({ i, m: f.label, v: `0x${f.vaddr.toString(16)}`, off: f.pageOff, len: bytes.length, p2: r.p2Staged ? 1 : 0, b0: bytes[0] });
      }
      if (r.status === 0 && r.result) ++compiled; else ++failed;
    }
    const wallMs = performance.now() - t0;
    const after = tc.getStats();
    const d = {};
    for (const k of Object.keys(after)) d[k] = after[k] - before[k];
    console.log(`[Z3-W502C-PY] label=${label} compiled=${compiled} failed=${failed} wall_ms=${wallMs.toFixed(2)} ` +
      `tpl_hits=${d.tpl_hits} tpl_misses=${d.tpl_misses} tpl_p2_peeks=${d.tpl_p2_peeks} tpl_rec=${d.tpl_recorded} tpl_decl=${d.tpl_declines} ` +
      `codegen_saved=${d.codegen_saved} tpl_vex=${d.tpl_verify_exact} tpl_vmis=${d.tpl_verify_mismatch} ` +
      `fe_lookups=${d.lookups} fe_rec=${d.recorded} tpl_decl_hist=${JSON.stringify(after.tplDecl)} tpl_d0_sub=${JSON.stringify(after.tplD0Sub)}`);
    if (recDiag.length > 0) console.log(`[Z3-W502H-REREC] label=${label} sample=${JSON.stringify(recDiag)}`);
    return { compiled, failed, wallMs, d, after };
  }
  const tplCold = runTplPass('tpl_cold', {});
  const tplColdWire = tc.exportTplWire();
  assert(tplColdWire.length > 40, `expected non-empty cold template wire, got ${tplColdWire.length}`);
  const tplOn1 = runTplPass('tpl_on1', { diagRec: true });
  const tplOn2 = runTplPass('tpl_on2', {});
  const tplOn3 = runTplPass('tpl_on3', {});
  const tplVer = runTplPass('tpl_verify', { verify: true });
  const tplMut = runTplPass('tpl_mut16', { verify: true, mutateCount: 16 });
  const tplMutTail = runTplPass('tpl_mut_tail16', { verify: true, mutateTailCount: 16 });
  const tplWire = tplColdWire;
  const tplInvalRange = runTplPass('tpl_before_range_inval', {});
  assert.equal(tplInvalRange.d.tpl_hits, tplCold.d.tpl_recorded, 'must have live hits before selective op=3 invalidation');
  // Selective op=3 page-range invalidation must clear templates fail-closed (no stale hits).
  tc.ctrl(3, 0x10000000n, 4096);
  const tplInvalAfterRange = runTplPass('tpl_after_range_inval', {});
  assert.equal(tplInvalAfterRange.d.tpl_hits, 0, 'selective op=3 invalidation must clear stale template hits');
  const tplInval = runTplPass('tpl_inval', { invalidate: true });
  assert.equal(tplCold.after.lookups, 0, 'tpl_only must perform 0 FE lookups');
  assert.equal(tplCold.after.recorded, 0, 'tpl_only must perform 0 FE records');
  assert(tplCold.d.tpl_recorded > 0, 'tpl_cold must record templates');
  for (const r of [tplOn1, tplOn2, tplOn3]) {
    assert(r.d.tpl_hits === tplCold.d.tpl_recorded && r.d.tpl_recorded === 0 && r.d.codegen_saved === r.d.tpl_hits,
      'tpl_on must hit 100% of recorded templates with 0 re-records');
    assert(r.d.tpl_p2_peeks > 0, 'tpl_on must skip status-5 decodes via P2-peek');
  }
  assert(tplVer.d.tpl_hits === tplCold.d.tpl_recorded && tplVer.d.tpl_verify_exact === tplVer.d.tpl_hits && tplVer.d.tpl_verify_mismatch === 0,
    `tpl_verify mismatch: exact=${tplVer.d.tpl_verify_exact} hits=${tplVer.d.tpl_hits} mis=${tplVer.d.tpl_verify_mismatch}`);
  assert(tplMut.d.tpl_misses >= 16 && tplMut.d.tpl_verify_mismatch === 0, 'tpl_mut16 must reject mutated P1 bytes');
  assert(tplMutTail.d.tpl_misses >= 16 && tplMutTail.d.tpl_hits < tplVer.d.tpl_hits && tplMutTail.d.tpl_verify_mismatch === 0,
    `tpl_mut_tail16 must reject trailing fetch-window byte mutations (Desktop #51): hits=${tplMutTail.d.tpl_hits} ver_hits=${tplVer.d.tpl_hits}`);
  assert.equal(tplInval.d.tpl_hits, 0, 'tpl_inval must get 0 stale hits after invalidate');

  // Z3 W502g: Cross-instance template wire import (child-1 -> fresh child-2/3)
  function runXInstTpl(label, wireBytes, { epoch = 1n, verify = false }) {
    const ic = makeCompiler(reuseMod);
    ic.ctrl(0, epoch, 4096);
    ic.ctrl(2, 0n, 0);
    ic.ctrl(10, 0n, 1);
    ic.ctrl(11, 0n, 1 | (verify ? 2 : 0) | 4);
    const ti0 = performance.now();
    const impOk = ic.importTplWire(wireBytes);
    const impMs = performance.now() - ti0;
    const biases = new Map();
    for (const ms of modSpecs) biases.set(ms.label, freshBias());
    let compiled = 0, failed = 0;
    const t0 = performance.now();
    for (let i = 0; i < allFuncs.length; ++i) {
      const f = allFuncs[i];
      const bias = biases.get(f.label);
      const pc = bias + BigInt(f.vaddr);
      const r = ic.compileSlice(pc, f.slice, reqFlags, reqP2 => {
        const p2Vaddr = Number(reqP2 - bias);
        if (p2Vaddr >= f.seg.pVaddr && p2Vaddr < f.seg.pVaddr + f.seg.pFilesz) {
          const off = f.seg.pOffset + (p2Vaddr - f.seg.pVaddr);
          const len = Math.min(4096, f.seg.pFilesz - (p2Vaddr - f.seg.pVaddr));
          return f.buf.subarray(off, off + len);
        }
        return null;
      }, null, i, null);
      if (r.status === 0 && r.result) ++compiled; else ++failed;
    }
    const wallMs = performance.now() - t0;
    const st = ic.getStats();
    console.log(`[Z3-W502G-XINST] label=${label} imp_ok=${impOk ? 1 : 0} imp_ms=${impMs.toFixed(3)} wall_ms=${wallMs.toFixed(2)} ` +
      `compiled=${compiled} failed=${failed} tpl_hits=${st.tpl_hits} tpl_p2_peeks=${st.tpl_p2_peeks} codegen_saved=${st.codegen_saved} ` +
      `tpl_vex=${st.tpl_verify_exact} tpl_vmis=${st.tpl_verify_mismatch} imported=${st.imported} import_failed=${st.import_failed} rej=${st.tpl_imp_rej}`);
    return { impOk, impMs, wallMs, compiled, failed, st };
  }
  const xiOn = runXInstTpl('xinst_on', tplWire, {});
  // Z3 W502n: Measure pure steady-state post-import warm pass on the same fresh instance
  // vs pass 0 (isolates V8 Liftoff warmup from template replay cost).
  const xiWarmC = makeCompiler(reuseMod);
  xiWarmC.ctrl(0, 1n, 4096);
  xiWarmC.ctrl(2, 0n, 0);
  xiWarmC.ctrl(10, 0n, 1);
  xiWarmC.ctrl(11, 0n, 1 | 4);
  assert(xiWarmC.importTplWire(tplWire), 'xiWarm import failed');
  function runPassOn(ic, label) {
    const biases = new Map();
    for (const ms of modSpecs) biases.set(ms.label, freshBias());
    const b = ic.getStats();
    const t0 = performance.now();
    for (let i = 0; i < allFuncs.length; ++i) {
      const f = allFuncs[i];
      const bias = biases.get(f.label);
      ic.compileSlice(bias + BigInt(f.vaddr), f.slice, reqFlags, reqP2 => {
        const p2Vaddr = Number(reqP2 - bias);
        if (p2Vaddr >= f.seg.pVaddr && p2Vaddr < f.seg.pVaddr + f.seg.pFilesz) {
          const off = f.seg.pOffset + (p2Vaddr - f.seg.pVaddr);
          return f.buf.subarray(off, off + Math.min(4096, f.seg.pFilesz - (p2Vaddr - f.seg.pVaddr)));
        }
        return null;
      }, null, i, null);
    }
    const ms = performance.now() - t0;
    const a = ic.getStats();
    console.log(`[Z3-W502N-XINST] label=${label} wall_ms=${ms.toFixed(2)} tpl_hits=${a.tpl_hits - b.tpl_hits} tpl_p2_peeks=${a.tpl_p2_peeks - b.tpl_p2_peeks} tpl_rec=${a.tpl_recorded - b.tpl_recorded}`);
    return ms;
  }
  const xiColdMs = runPassOn(xiWarmC, 'xinst_pass1_cold');
  const xiWarmMs = runPassOn(xiWarmC, 'xinst_pass2_warm');
  void xiColdMs; void xiWarmMs;
  const xiVer = runXInstTpl('xinst_verify', tplWire, { verify: true });
  const badTplWire = Uint8Array.from(tplWire);
  badTplWire[badTplWire.length >> 1] ^= 0x01;
  const xiTamper = runXInstTpl('xinst_tamper', badTplWire, {});
  const xiBadEpoch = runXInstTpl('xinst_bad_epoch', tplWire, { epoch: 2n });
  // Z3 W502h: Structural fail-closed negative tests for op=15 (re-signed with valid FNV-1a-64)
  function fnv64(bytes) {
    let h = 0xcbf29ce484222325n;
    const mask = 0xffffffffffffffffn;
    for (let i = 0; i < bytes.length; ++i) {
      h ^= BigInt(bytes[i]);
      h = (h * 0x100000001b3n) & mask;
    }
    return h;
  }
  function reSignTplWire(buf) {
    const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
    dv.setBigUint64(32, fnv64(buf.subarray(40)), true);
    return buf;
  }
  function checkRejectWire(label, mutBuf) {
    const ic = makeCompiler(reuseMod);
    ic.ctrl(0, 1n, 4096);
    ic.ctrl(2, 0n, 0);
    ic.ctrl(10, 0n, 1);
    ic.ctrl(11, 0n, 1 | 4);
    const ok = ic.importTplWire(mutBuf);
    const st = ic.getStats();
    assert(!ok && st.import_failed === 1 && st.imported === 0 && st.tpl_imp_rej > 0, `${label} must fail closed: ok=${ok} failed=${st.import_failed} imp=${st.imported} rej=${st.tpl_imp_rej}`);
    return `${label}:${st.tpl_imp_rej}`;
  }
  const e0Dv = new DataView(tplWire.buffer, tplWire.byteOffset, tplWire.byteLength);
  const wVer = e0Dv.getUint32(8, true);
  const wCnt = e0Dv.getUint32(12, true);
  let e0Off = 40;
  let wPoolCount = 0;
  let wPoolBytes = 0;
  if (wVer === 2) {
    wPoolCount = e0Dv.getUint32(e0Off, true); e0Off += 4;
    for (let p = 0; p < wPoolCount; ++p) {
      const pl = e0Dv.getUint32(e0Off, true);
      wPoolBytes += 4 + pl;
      e0Off += 4 + pl;
    }
  }
  {
    let cur = e0Off, wasmB = 0, relB = 0, mkrB = 0, metaB = 0;
    for (let i = 0; i < wCnt; ++i) {
      const p1L = e0Dv.getUint32(cur + 72, true);
      const p2L = e0Dv.getUint32(cur + 76, true);
      const wL = e0Dv.getUint32(cur + 80, true);
      const rC = e0Dv.getUint32(cur + 84, true);
      const mC = e0Dv.getUint32(cur + 88, true);
      const refB = wVer === 2 ? (8 + (p2L > 0 ? 8 : 0)) : (p1L + p2L);
      metaB += 124 + (wVer === 2 ? refB : 0);
      wasmB += wL;
      relB += rC * 12;
      mkrB += mC * 4;
      cur += 124 + refB + wL + rC * 12 + mC * 4;
    }
    console.log(`[Z3-W502N-WIRE] ver=${wVer} total=${tplWire.length} entries=${wCnt} pool_cnt=${wPoolCount} pool_bytes=${wPoolBytes} wasm_bytes=${wasmB} reloc_bytes=${relB} marker_bytes=${mkrB} meta_bytes=${metaB}`);
  }
  const e0P1Len = e0Dv.getUint32(e0Off + 72, true);
  const e0P2Len = e0Dv.getUint32(e0Off + 76, true);
  const e0WLen = e0Dv.getUint32(e0Off + 80, true);
  const e0RCount = e0Dv.getUint32(e0Off + 84, true);
  const e0WOff = wVer === 2
      ? (e0Off + 124 + 8 + (e0P2Len > 0 ? 8 : 0))
      : (e0Off + 124 + e0P1Len + e0P2Len);
  const negPassed = [];
  // 1. Truncated
  negPassed.push(checkRejectWire('trunc', tplWire.subarray(0, tplWire.length - 1)));
  // 2. Trailing byte (re-signed so Pos != Len fires)
  const wTrail = new Uint8Array(tplWire.length + 1);
  wTrail.set(tplWire);
  negPassed.push(checkRejectWire('trailing', reSignTplWire(wTrail)));
  // 3. Bad magic (re-signed)
  const wMagic = Uint8Array.from(tplWire); wMagic[0] ^= 0x01;
  negPassed.push(checkRejectWire('bad_magic', reSignTplWire(wMagic)));
  // 4. Bad Wasm header (re-signed)
  const wHdr = Uint8Array.from(tplWire); wHdr[e0WOff] ^= 0x01;
  negPassed.push(checkRejectWire('bad_wasm_hdr', reSignTplWire(wHdr)));
  // 5. Unknown SnapshotMarkerFlags bit (re-signed)
  const wMFlags = Uint8Array.from(tplWire);
  new DataView(wMFlags.buffer).setUint32(e0Off + 60, 0x80, true);
  negPassed.push(checkRejectWire('bad_marker_flags', reSignTplWire(wMFlags)));
  // 6. Out-of-bounds VerP2Span (re-signed)
  const wP2Span = Uint8Array.from(tplWire);
  new DataView(wP2Span.buffer).setUint32(e0Off + 68, 0xffff, true);
  negPassed.push(checkRejectWire('bad_p2span', reSignTplWire(wP2Span)));
  // 7. Corrupt EntryPageOff (re-signed)
  const wEOff = Uint8Array.from(tplWire);
  new DataView(wEOff.buffer).setBigUint64(e0Off + 8, e0Dv.getBigUint64(e0Off + 8, true) ^ 1n, true);
  negPassed.push(checkRejectWire('bad_entry_off', reSignTplWire(wEOff)));
  // 8. Bad pool ref (v2, re-signed)
  if (wVer === 2) {
    const wPoolRef = Uint8Array.from(tplWire);
    new DataView(wPoolRef.buffer).setUint32(e0Off + 124, wPoolCount + 1, true);
    negPassed.push(checkRejectWire('bad_pool_ref', reSignTplWire(wPoolRef)));
  }
  // 8b. Bad pool header count (v2, re-signed) -> rej=24
  if (wVer === 2) {
    const wPoolHdr = Uint8Array.from(tplWire);
    new DataView(wPoolHdr.buffer).setUint32(40, 0x10001, true);
    negPassed.push(checkRejectWire('bad_pool_hdr', reSignTplWire(wPoolHdr)));
    // Z3 W502o: Re-encode exported v2 wire back to legacy Z3TPL001 v1 and verify full backward-compat import!
    const poolSlices = [];
    let pOff = 44;
    for (let p = 0; p < wPoolCount; ++p) {
      const pl = e0Dv.getUint32(pOff, true);
      poolSlices.push(tplWire.subarray(pOff + 4, pOff + 4 + pl));
      pOff += 4 + pl;
    }
    const v1Parts = [Uint8Array.from(tplWire.subarray(0, 40))];
    new DataView(v1Parts[0].buffer).setUint32(8, 1, true); // ver=1
    let cur = pOff;
    for (let i = 0; i < wCnt; ++i) {
      const p1L = e0Dv.getUint32(cur + 72, true);
      const p2L = e0Dv.getUint32(cur + 76, true);
      const wL = e0Dv.getUint32(cur + 80, true);
      const rC = e0Dv.getUint32(cur + 84, true);
      const mC = e0Dv.getUint32(cur + 88, true);
      v1Parts.push(tplWire.subarray(cur, cur + 124));
      let rCur = cur + 124;
      const p1Id = e0Dv.getUint32(rCur, true), p1Off = e0Dv.getUint32(rCur + 4, true); rCur += 8;
      v1Parts.push(poolSlices[p1Id].subarray(p1Off, p1Off + p1L));
      if (p2L > 0) {
        const p2Id = e0Dv.getUint32(rCur, true), p2Off = e0Dv.getUint32(rCur + 4, true); rCur += 8;
        v1Parts.push(poolSlices[p2Id].subarray(p2Off, p2Off + p2L));
      }
      const tailLen = wL + rC * 12 + mC * 4;
      v1Parts.push(tplWire.subarray(rCur, rCur + tailLen));
      cur = rCur + tailLen;
    }
    const v1Total = v1Parts.reduce((s, a) => s + a.length, 0);
    const v1Wire = new Uint8Array(v1Total);
    let dst = 0;
    for (const part of v1Parts) { v1Wire.set(part, dst); dst += part.length; }
    reSignTplWire(v1Wire);
    const v1c = makeCompiler(reuseMod);
    v1c.ctrl(0, 1n, 4096); v1c.ctrl(2, 0n, 0); v1c.ctrl(10, 0n, 1); v1c.ctrl(11, 0n, 1 | 2 | 4);
    assert(v1c.importTplWire(v1Wire), `v1 compat import failed (rej=${v1c.stat(30)})`);
    const v1Biases = new Map();
    for (const ms of modSpecs) v1Biases.set(ms.label, freshBias());
    for (let i = 0; i < allFuncs.length; ++i) {
      const f = allFuncs[i];
      const bias = v1Biases.get(f.label);
      v1c.compileSlice(bias + BigInt(f.vaddr), f.slice, reqFlags, reqP2 => {
        const p2Vaddr = Number(reqP2 - bias);
        if (p2Vaddr >= f.seg.pVaddr && p2Vaddr < f.seg.pVaddr + f.seg.pFilesz) {
          const off = f.seg.pOffset + (p2Vaddr - f.seg.pVaddr);
          return f.buf.subarray(off, off + Math.min(4096, f.seg.pFilesz - (p2Vaddr - f.seg.pVaddr)));
        }
        return null;
      }, null, i, null);
    }
    const v1St = v1c.getStats();
    assert(v1St.imported === tplCold.d.tpl_recorded && v1St.tpl_hits === tplCold.d.tpl_recorded &&
      v1St.tpl_verify_exact === v1St.tpl_hits && v1St.tpl_verify_mismatch === 0,
      `v1 compat verify failed: imp=${v1St.imported} hits=${v1St.tpl_hits} vex=${v1St.tpl_verify_exact} mis=${v1St.tpl_verify_mismatch}`);
    console.log(`[PASS] Z3 W502o V1CompatRoundTrip: v1_bytes=${v1Wire.length} v2_bytes=${tplWire.length} saved_pct=${(100 * (v1Wire.length - tplWire.length) / v1Wire.length).toFixed(1)} verify=${v1St.tpl_verify_exact}/${v1St.tpl_hits}`);
  }
  // 9. Corrupt 10-byte reloc slot inside entry 0 (re-signed) if RCount > 0
  if (e0RCount > 0) {
    const r0ModOff = e0Dv.getUint32(e0WOff + e0WLen, true);
    const wRel = Uint8Array.from(tplWire);
    wRel[e0WOff + r0ModOff] ^= 0x01;
    negPassed.push(checkRejectWire('bad_reloc_slot', reSignTplWire(wRel)));
  }
  console.log(`[Z3-W502H-NEG] ver=${wVer} pool=${wPoolCount} rejected=${negPassed.length} cases=${JSON.stringify(negPassed)}`);
  // Z3 W502p: cap overflow reject=4, ModeHash cross-mode isolation, and mem32 real-Python xinst op=12..15 verify
  {
    // 1. Cap overflow atomic fail-closed reject (cap=64 < 358 entries -> rej=4)
    const capC = makeCompiler(reuseMod);
    capC.ctrl(0, 1n, 64); capC.ctrl(2, 0n, 0); capC.ctrl(10, 0n, 1); capC.ctrl(11, 0n, 1 | 4);
    const capOk = capC.importTplWire(tplWire);
    const capSt = capC.getStats();
    assert(!capOk && capSt.import_failed === 1 && capSt.imported === 0 && capSt.tpl_imp_rej === 4,
      `cap=64 overflow must reject with code 4: ok=${capOk} failed=${capSt.import_failed} imp=${capSt.imported} rej=${capSt.tpl_imp_rej}`);
    // 2. ModeHash cross-mode isolation (0 stale hits across allow_syscall, inline_tlb, and mem32/mem64)
    function checkModeIso(label, wire, { allowSys = 1, flags = reqFlags }) {
      const mc = makeCompiler(reuseMod);
      mc.ctrl(0, 1n, 4096); mc.ctrl(2, 0n, 0); mc.ctrl(10, 0n, allowSys); mc.ctrl(11, 0n, 1 | 4);
      assert(mc.importTplWire(wire), `${label} import failed (rej=${mc.stat(30)})`);
      const before = mc.getStats();
      const biases = new Map();
      for (const ms of modSpecs) biases.set(ms.label, freshBias());
      for (let i = 0; i < allFuncs.length; ++i) {
        const f = allFuncs[i];
        const bias = biases.get(f.label);
        mc.compileSlice(bias + BigInt(f.vaddr), f.slice, flags, reqP2 => {
          const p2Vaddr = Number(reqP2 - bias);
          if (p2Vaddr >= f.seg.pVaddr && p2Vaddr < f.seg.pVaddr + f.seg.pFilesz) {
            const off = f.seg.pOffset + (p2Vaddr - f.seg.pVaddr);
            return f.buf.subarray(off, off + Math.min(4096, f.seg.pFilesz - (p2Vaddr - f.seg.pVaddr)));
          }
          return null;
        }, null, i, null);
      }
      const after = mc.getStats();
      const hits = after.tpl_hits - before.tpl_hits;
      assert.equal(hits, 0, `${label} must produce 0 stale cross-mode hits, got ${hits}`);
      return `${label}:0`;
    }
    const MEM32_FLAG = 0x200;
    const m64ToNoSys = checkModeIso('no_sys', tplWire, { allowSys: 0, flags: reqFlags });
    const m64ToInlTlb = checkModeIso('inl_tlb', tplWire, { allowSys: 1, flags: reqFlags | INLINE_TLB_FLAG });
    const m64ToMem32 = checkModeIso('m64_to_m32', tplWire, { allowSys: 1, flags: reqFlags | MEM32_FLAG });
    // 3. mem32 real-Python cross-instance export/import + byte-exact verify + mem32->mem64 isolation
    const m32Flags = reqFlags | MEM32_FLAG;
    const m32Rec = makeCompiler(reuseMod);
    m32Rec.ctrl(0, 1n, 4096); m32Rec.ctrl(2, 0n, 0); m32Rec.ctrl(10, 0n, 1); m32Rec.ctrl(11, 0n, 1 | 4);
    const m32Biases = new Map();
    for (const ms of modSpecs) m32Biases.set(ms.label, freshBias());
    for (let i = 0; i < allFuncs.length; ++i) {
      const f = allFuncs[i];
      const bias = m32Biases.get(f.label);
      m32Rec.compileSlice(bias + BigInt(f.vaddr), f.slice, m32Flags, reqP2 => {
        const p2Vaddr = Number(reqP2 - bias);
        if (p2Vaddr >= f.seg.pVaddr && p2Vaddr < f.seg.pVaddr + f.seg.pFilesz) {
          const off = f.seg.pOffset + (p2Vaddr - f.seg.pVaddr);
          return f.buf.subarray(off, off + Math.min(4096, f.seg.pFilesz - (p2Vaddr - f.seg.pVaddr)));
        }
        return null;
      }, null, i, null);
    }
    const m32RecSt = m32Rec.getStats();
    const m32Wire = m32Rec.exportTplWire();
    assert(m32RecSt.tpl_recorded > 0 && m32RecSt.tpl_declines === 0 && m32Wire.length > 40,
      `mem32 record failed: rec=${m32RecSt.tpl_recorded} decl=${m32RecSt.tpl_declines} wire=${m32Wire.length}`);
    const m32Ver = makeCompiler(reuseMod);
    m32Ver.ctrl(0, 1n, 4096); m32Ver.ctrl(2, 0n, 0); m32Ver.ctrl(10, 0n, 1); m32Ver.ctrl(11, 0n, 1 | 2 | 4);
    const tImp = performance.now();
    assert(m32Ver.importTplWire(m32Wire), `mem32 xinst import failed (rej=${m32Ver.stat(30)})`);
    const m32ImpMs = performance.now() - tImp;
    const m32VBiases = new Map();
    for (const ms of modSpecs) m32VBiases.set(ms.label, freshBias());
    for (let i = 0; i < allFuncs.length; ++i) {
      const f = allFuncs[i];
      const bias = m32VBiases.get(f.label);
      m32Ver.compileSlice(bias + BigInt(f.vaddr), f.slice, m32Flags, reqP2 => {
        const p2Vaddr = Number(reqP2 - bias);
        if (p2Vaddr >= f.seg.pVaddr && p2Vaddr < f.seg.pVaddr + f.seg.pFilesz) {
          const off = f.seg.pOffset + (p2Vaddr - f.seg.pVaddr);
          return f.buf.subarray(off, off + Math.min(4096, f.seg.pFilesz - (p2Vaddr - f.seg.pVaddr)));
        }
        return null;
      }, null, i, null);
    }
    const m32VSt = m32Ver.getStats();
    assert(m32VSt.imported === m32RecSt.tpl_recorded && m32VSt.tpl_hits === m32RecSt.tpl_recorded &&
      m32VSt.tpl_verify_exact === m32VSt.tpl_hits && m32VSt.tpl_verify_mismatch === 0,
      `mem32 xinst verify failed: imp=${m32VSt.imported} hits=${m32VSt.tpl_hits} vex=${m32VSt.tpl_verify_exact} mis=${m32VSt.tpl_verify_mismatch}`);
    const m32ToM64 = checkModeIso('m32_to_m64', m32Wire, { allowSys: 1, flags: reqFlags });
    console.log(`[PASS] Z3 W502p ModeIsoAndMem32XInst: cap64_rej=${capSt.tpl_imp_rej} iso=${JSON.stringify([m64ToNoSys, m64ToInlTlb, m64ToMem32, m32ToM64])} mem32_rec=${m32RecSt.tpl_recorded} mem32_decl=${m32RecSt.tpl_declines} mem32_wire=${m32Wire.length} mem32_imp_ms=${m32ImpMs.toFixed(3)} mem32_hits=${m32VSt.tpl_hits} mem32_peeks=${m32VSt.tpl_p2_peeks} mem32_verify=${m32VSt.tpl_verify_exact}/${m32VSt.tpl_hits} traps=0`);
  }
  assert(xiOn.impOk && xiOn.st.imported === tplCold.d.tpl_recorded && xiOn.st.tpl_hits === tplCold.d.tpl_recorded &&
    xiOn.st.tpl_p2_peeks > 0 && xiOn.st.codegen_saved === xiOn.st.tpl_hits, 'xinst_on must import and reuse 100% of templates');
  assert(xiVer.impOk && xiVer.st.tpl_hits === tplCold.d.tpl_recorded && xiVer.st.tpl_verify_exact === xiVer.st.tpl_hits && xiVer.st.tpl_verify_mismatch === 0,
    'xinst_verify must be 100% byte-exact');
  assert(!xiTamper.impOk && xiTamper.st.import_failed === 1, 'xinst_tamper must fail closed');
  assert(!xiBadEpoch.impOk && xiBadEpoch.st.import_failed === 1, 'xinst_bad_epoch must fail closed');
  const tplOnWall = (tplOn1.wallMs + tplOn2.wallMs + tplOn3.wallMs) / 3;
  const tplOnHits = (tplOn1.d.tpl_hits + tplOn2.d.tpl_hits + tplOn3.d.tpl_hits) / 3;
  const tplOnPeeks = (tplOn1.d.tpl_p2_peeks + tplOn2.d.tpl_p2_peeks + tplOn3.d.tpl_p2_peeks) / 3;
  const tplWallSavedPct = off.wallMs > 0 ? (100 * (off.wallMs - tplOnWall)) / off.wallMs : 0;
  const xiSavedPct = off.wallMs > 0 ? (100 * (off.wallMs - xiOn.wallMs)) / off.wallMs : 0;
  console.log(`[PASS] Z3 W502c SnapshotDynPythonTemplateOnly: funcs=361 tpl_recorded=${tplCold.d.tpl_recorded} tpl_declines=${tplCold.d.tpl_declines} ` +
    `tpl_hits=${tplOnHits.toFixed(1)} tpl_p2_peeks=${tplOnPeeks.toFixed(1)} codegen_calls_saved=${tplOnHits.toFixed(1)} ` +
    `off_wall_ms=${off.wallMs.toFixed(2)} fe_on_ms=${onWall.toFixed(2)} tpl_only_wall_ms=${tplOnWall.toFixed(2)} ` +
    `tpl_wall_saved_pct=${tplWallSavedPct.toFixed(1)} tpl_verify=${tplVer.d.tpl_verify_exact}/${tplVer.d.tpl_hits} ` +
    `tpl_wire_bytes=${tplWire.length} xinst_imp_ms=${xiOn.impMs.toFixed(3)} xinst_wall_ms=${xiOn.wallMs.toFixed(2)} ` +
    `xinst_saved_pct=${xiSavedPct.toFixed(1)} xinst_hits=${xiOn.st.tpl_hits} xinst_verify=${xiVer.st.tpl_verify_exact}/${xiVer.st.tpl_hits} ` +
    `tpl_mut_misses=${tplMut.d.tpl_misses} tpl_inval_hits=${tplInval.d.tpl_hits} traps=0`);
}
