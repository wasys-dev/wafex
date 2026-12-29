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
        const pages = BigInt(Math.ceil(b / 65536));
        const p = memory.grow(pages) * 65536n;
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
    received = false;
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
          received = false;
          status = e.WafexCompileSnapshot(0x4d430001);
          p2Staged = true;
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

  function getStats() {
    const names = ['lookups', 'hits', 'misses', 'skipped', 'decodes', 'recorded', 'record_rejects',
      'size', 'evictions', 'verify_exact', 'verify_mismatch', 'imported', 'import_failed',
      'wire_bytes', 'inv_ok', 'p2_skips', 'verify_p2_aborts', 'status5_aborts'];
    const o = {};
    names.forEach((k, i) => { o[k] = stat(i); });
    const rej = {};
    for (let r = 0; r < 14; ++r) {
      const c = Number(ctrl(9, 0n, r));
      if (c > 0) rej[`r${r}`] = c;
    }
    o.rej = rej;
    return o;
  }

  return { e, ctrl, stat, compileSlice, exportWire, importWire, getStats };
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
  allowSyscall = true, wire = null, mutateCount = 0, invalLabel = null }) {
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
    });
    if (r.p2Staged) ++p2Staged;
    if (verify && r.p2Staged && p2Staged <= 5) {
      console.log(`[Z3-W500-VP2] i=${i} mod=${f.label} vaddr=0x${f.vaddr.toString(16)} slice_len=${f.slice.length} ` +
        `hits=${c.stat(1)} vp2=${c.stat(16)} s5=${c.stat(17)} vex=${c.stat(9)}`);
    }
    if (r.status === 0 && r.result) ++compiled;
    else { ++failed; if (r.status === 5) ++status5; }
  }
  const wallMs = performance.now() - t0;
  const outWire = (useReuse && write) ? c.exportWire() : new Uint8Array(0);
  const st = c.getStats();
  console.log(`[Z3-W500-RUN] label=${label} compiled=${compiled} failed=${failed} status5=${status5} p2_staged=${p2Staged} ` +
    `wall_ms=${wallMs.toFixed(2)} import_ms=${importMs.toFixed(3)} imported_ok=${importedOk ? 1 : 0} ` +
    `lookups=${st.lookups} hits=${st.hits} misses=${st.misses} skipped=${st.skipped} p2_skips=${st.p2_skips} ` +
    `decodes=${st.decodes} recorded=${st.recorded} record_rejects=${st.record_rejects} ` +
    `status5_aborts=${st.status5_aborts} verify_p2_aborts=${st.verify_p2_aborts} ` +
    `imported=${st.imported} import_failed=${st.import_failed} wire_bytes=${outWire.length} ` +
    `size=${st.size} evictions=${st.evictions} verify_exact=${st.verify_exact} verify_mismatch=${st.verify_mismatch} ` +
    `inv_ok=${st.inv_ok} inval_removed=${invalRemoved} rej=${JSON.stringify(st.rej)}`);
  return { compiled, failed, p2Staged, wallMs, importMs, importedOk, wire: outWire, st };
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
const cold = runLaunch('cold', { useReuse: true, write: true, allowSyscall: true });
const on1 = runLaunch('on1', { useReuse: true, wire: cold.wire, allowSyscall: true });
const on2 = runLaunch('on2', { useReuse: true, wire: cold.wire, allowSyscall: true });
const on3 = runLaunch('on3', { useReuse: true, wire: cold.wire, allowSyscall: true });
const verify = runLaunch('verify', { useReuse: true, wire: cold.wire, verify: true, allowSyscall: true });
const cap = runLaunch('cap64', { useReuse: true, wire: cold.wire, cap: 64, allowSyscall: true });
const mut = runLaunch('mut16', { useReuse: true, wire: cold.wire, verify: true, mutateCount: 16, allowSyscall: true });
const provEpoch = runLaunch('prov_epoch', { useReuse: true, wire: cold.wire, epoch: 2n, allowSyscall: true });
const provOpt = runLaunch('prov_opt_tlb', { useReuse: true, wire: cold.wire, flags: BASE_FLAGS | INLINE_TLB_FLAG, allowSyscall: true });
const inval = runLaunch('inval_all', { useReuse: true, wire: cold.wire, invalLabel: 'python3', allowSyscall: true });
const tampered = Uint8Array.from(cold.wire);
if (tampered.length > 0) tampered[tampered.length >> 1] ^= 0x01;
const tamper = runLaunch('tamper', { useReuse: true, wire: tampered, allowSyscall: true });

assert.equal(off.st.lookups, 0, 'default OFF must do zero lookups');
assert.equal(off.st.hits, 0, 'default OFF must have zero hits');
assert(cold.wire.length > 0 && cold.st.recorded > 0, 'cold must export non-empty wire');
for (const r of [on1, on2, on3]) {
  assert(r.importedOk && r.st.hits > 0 && r.st.inv_ok === 1, 'on run must reuse entries cleanly');
  assert.equal(r.st.decodes + r.st.status5_aborts, r.st.misses, 'decodes + status5_aborts must equal misses');
}
assert(verify.st.verify_exact > 0 && verify.st.verify_mismatch === 0 &&
  verify.st.verify_exact + verify.st.verify_p2_aborts === verify.st.hits,
  `verify mismatch: exact=${verify.st.verify_exact} vp2=${verify.st.verify_p2_aborts} hits=${verify.st.hits} mis=${verify.st.verify_mismatch}`);
assert(cap.st.size <= 64 && cap.st.evictions > 0 && cap.st.inv_ok === 1, 'cap must stay bounded with evictions');
assert(mut.st.misses >= 16 && mut.st.verify_mismatch === 0, 'mut must reject changed bytes cleanly');
assert.equal(provEpoch.st.hits, 0, 'prov_epoch must get zero hits');
assert.equal(provOpt.st.hits, 0, 'prov_opt must get zero hits');
assert.equal(inval.st.hits, 0, 'inval_all must get zero stale hits');
assert(!tamper.importedOk && tamper.st.import_failed === 1 && tamper.st.hits === 0, 'tamper must fail closed');

const avg = (arr, f) => arr.reduce((s, x) => s + f(x), 0) / arr.length;
const onHits = avg([on1, on2, on3], r => r.st.hits);
const onDecodes = avg([on1, on2, on3], r => r.st.decodes);
const onLookups = avg([on1, on2, on3], r => r.st.lookups);
const onWall = avg([on1, on2, on3], r => r.wallMs);
const onImp = avg([on1, on2, on3], r => r.importMs);
const savedPct = onLookups > 0 ? (100 * onHits) / onLookups : 0;
const wallSavedPct = off.wallMs > 0 ? (100 * (off.wallMs - onWall)) / off.wallMs : 0;

console.log(`[PASS] Z3 W500 SnapshotDynPythonMultiblockReuse: modules=${JSON.stringify(perModCount)} funcs=${allFuncs.length} ` +
  `compiled=${off.compiled} default_off_zero_work=1 linked_mb_flags=0x${BASE_FLAGS.toString(16)} ` +
  `cold_no_sys_rec=${coldNoSys.st.recorded} cold_no_sys_rej=${coldNoSys.st.record_rejects} ` +
  `cold_recorded=${cold.st.recorded} cold_record_rejects=${cold.st.record_rejects} cold_p2_skips=${cold.st.p2_skips} ` +
  `cold_wire_bytes=${cold.wire.length} on_lookups=${onLookups.toFixed(1)} on_hits=${onHits.toFixed(1)} on_decodes=${onDecodes.toFixed(1)} ` +
  `frontend_saved_pct=${savedPct.toFixed(1)} off_wall_ms=${off.wallMs.toFixed(2)} on_wall_ms=${onWall.toFixed(2)} ` +
  `wall_saved_pct=${wallSavedPct.toFixed(1)} on_import_ms=${onImp.toFixed(3)} ` +
  `verify=${verify.st.verify_exact}/${verify.st.hits} cap_size=${cap.st.size} cap_evictions=${cap.st.evictions} ` +
  `mut_misses=${mut.st.misses} prov_epoch_hits=${provEpoch.st.hits} prov_opt_hits=${provOpt.st.hits} ` +
  `inval_hits=${inval.st.hits} tamper_import_failed=${tamper.st.import_failed} tamper_hits=${tamper.st.hits} ` +
  `cold_rej=${JSON.stringify(cold.st.rej)}`);
