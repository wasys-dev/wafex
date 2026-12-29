// SPDX-License-Identifier: MIT
// Z3 W502 Regression & Diagnostic: matches Chrome Python flags EXACTLY
// (mem32=true, hoist=true, tail=true, multiblock=true, branchPage=true,
// reuse=true -> request=0x05009702), marker_mode=0 (individual pilot.marker
// callbacks), cap=4096 ByteBudgetEvictions churn, exact failing guestHex
// probes, and strict VERIFY marker-count hygiene (64 not 128).
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import crypto from 'node:crypto';
import fs from 'node:fs';

const [reusePath] = process.argv.slice(2);
assert(reusePath, 'usage: node test/z3-w502-eviction-churn-replay.mjs <reuse-compiler.wasm>');

const reuseMod = new WebAssembly.Module(fs.readFileSync(reusePath));
// Chrome Python flags: mode=2 | TAIL(0x100) | MEM32(0x200) | HOIST(0x400) |
// MULTIBLOCK(0x1000) | SKIP_OPS(0x8000) | BRANCH_PAGE(0x01000000) = 0x01009702
const BASE_FLAGS_MEM32 = 2 | 0x100 | 0x200 | 0x400 | 0x1000 | 0x8000 | 0x01000000;
const BASE_FLAGS_MEM64 = 2 | 0x100 | 0x400 | 0x1000 | 0x8000 | 0x01000000;
const REUSE_FLAG = 0x04000000;
assert.equal((BASE_FLAGS_MEM32 | REUSE_FLAG) >>> 0, 83924738);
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
  let reservedMaps = 0, reservedBytes = 0;
  function reserveCompilerMap(length) {
    const begin = memory.buffer.byteLength;
    const end = begin + Math.ceil(length / 65536) * 65536;
    assert(Number.isSafeInteger(end));
    assert.equal(typeof e?.__wasm_brk_update, 'function', 'missing SDK __wasm_brk_update export');
    assert.equal(e.__wasm_brk_update(BigInt(end)), BigInt(end), 'cannot reserve compiler mapping');
    assert(memory.buffer.byteLength >= end);
    ++reservedMaps;
    reservedBytes += end - begin;
    return BigInt(begin);
  }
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
          process.stderr.write(Buffer.from(u8(p, n)));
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
      case 222: return reserveCompilerMap(b);
      case 215: return 0n;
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
  e = new WebAssembly.Instance(mod, imports).exports;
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
    // marker_mode = 0 so every individual pilot.marker callback fires (matches Chrome verify!).
    let status = e.WafexCompileSnapshot(0);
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
          status = e.WafexCompileSnapshot(0);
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
      'p1_hits', 'p2_hits', 'p2_recorded', 'p2_peek_hits',
      'tpl_hits', 'tpl_misses', 'tpl_recorded', 'tpl_declines',
      'codegen_saved', 'tpl_verify_exact', 'tpl_verify_mismatch', 'tpl_evictions', 'tpl_imp_rej', 'tpl_p2_peeks', 'tpl_live_bytes', 'tpl_live_count'];
    const o = {};
    names.forEach((k, i) => { o[k] = stat(i); });
    const d0Sub = {};
    for (let s = 0; s < 5; ++s) {
      const c = Number(ctrl(9, 2n, s));
      if (c > 0) d0Sub[`s${s}`] = c;
    }
    o.tpl_d0_sub = d0Sub;
    const td = {};
    for (let i = 0; i < 8; ++i) {
      const v = Number(ctrl(9, 1n, i));
      if (v > 0) td[`d${i}`] = v;
    }
    o.tpl_decl_hist = td;
    return o;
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

  return { ctrl, compileSlice, getStats, exportTplWire, importTplWire, heapStats: () => ({ reservedMaps, reservedBytes }) };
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
  allFuncs.push(...extractFuncs(p, p, 1600));
  if (allFuncs.length >= 6000) break;
}

// Synthetic PyTypeObject inherit_slots 64-insn sequences matching the 4 Chrome Python traps.
const chromeHexes = [
  '4b8b5cf820488b4308f680ab000000800f841d030000498b46604c8bab000100',
  '4885d2750d488b43384885c00f85230b00004983be8000000000751df683a900',
  '4883785000750d488b7a504885ff0f85621200004883785800750d488b7a5848',
  '4883b890000000007510488bba900000004885ff0f85001100004883b8980000',
];
const synthFuncs = chromeHexes.map((hex, idx) => {
  const b = new Uint8Array(960);
  const head = Buffer.from(hex, 'hex');
  b.set(head, 0);
  b.fill(0x90, head.length, 959);
  b[959] = 0xc3;
  return { label: `synth-${idx}`, vaddr: 0x5000 + idx * 0x1000 + 0xbee, synth: true, slice: b };
});

console.log(`[Z3-W502-DIAG] corpus_funcs=${allFuncs.length} synth=${synthFuncs.length} elfs=${elfSet.size}`);

function runPass(label, { useReuse, baseFlags, verify, read = true, write = true, tpl = false, tplVerify = false, tplOnly = false, cap, maxPerPass, refMarkers = null }) {
  const c = makeCompiler(reuseMod);
  if (useReuse) {
    c.ctrl(0, 1n, cap);
    const modeBits = (verify ? 1 : 0) | (write ? 0 : 2) | (read ? 0 : 4);
    c.ctrl(2, 0n, modeBits);
    c.ctrl(10, 0n, 1);
    if (tpl) c.ctrl(11, 0n, 1 | (tplVerify ? 2 : 0) | (tplOnly ? 4 : 0));
  }
  const biases = new Map();
  let nextBias = 0x7fff10000000n;
  for (const p of elfSet) { biases.set(p, nextBias); nextBias += 0x01000000n; }
  for (const sf of synthFuncs) { biases.set(sf.label, nextBias); nextBias += 0x01000000n; }
  const reqFlags = useReuse ? (baseFlags | REUSE_FLAG) : baseFlags;
  const work = [...synthFuncs, ...allFuncs.slice(0, maxPerPass)];
  let traps = 0, markerMismatches = 0, dupMarkerLeaks = 0, verifyVsRefDiffs = 0, compiled = 0, firstTrap = null, firstMarker = null;
  const markerMap = refMarkers ? null : new Map();
  const t0 = performance.now();
  for (let pass = 0; pass < 2; ++pass) {
    const passShift = BigInt(pass) * 0x10000000n;
    for (let i = 0; i < work.length; ++i) {
      const f = work[i];
      const bias = biases.get(f.label) + passShift;
      const pc = bias + BigInt(f.vaddr);
      try {
        const r = c.compileSlice(pc, f.slice, reqFlags, f.synth ? null : (reqP2 => {
          const p2Vaddr = Number(reqP2 - bias);
          if (p2Vaddr >= f.seg.pVaddr && p2Vaddr < f.seg.pVaddr + f.seg.pFilesz) {
            const off = f.seg.pOffset + (p2Vaddr - f.seg.pVaddr);
            const len = Math.min(4096, f.seg.pFilesz - (p2Vaddr - f.seg.pVaddr));
            return f.buf.subarray(off, off + len);
          }
          return null;
        }));
        if (r.status === 0 && r.result) {
          ++compiled;
          const key = `${pass}:${i}`;
          if (markerMap) markerMap.set(key, r.markers);
          if (refMarkers && refMarkers.has(key) && r.markers !== refMarkers.get(key)) {
            ++verifyVsRefDiffs;
          }
          if (r.markers !== r.result.decoded) {
            ++markerMismatches;
            if (verify && r.markers === r.result.decoded * 2) ++dupMarkerLeaks;
            if (!firstMarker) {
              firstMarker = { pass, i, pc: `0x${pc.toString(16)}`, size: f.slice.length, p2: r.p2Staged, markers: r.markers, decoded: r.result.decoded };
            }
          }
        }
      } catch (err) {
        ++traps;
        console.log(`[Z3-W502-TRAP] label=${label} pass=${pass} i=${i} pc=0x${pc.toString(16)} size=${f.slice.length} elf=${f.label} vaddr=0x${f.vaddr.toString(16)} hex=${Buffer.from(f.slice.subarray(0, 32)).toString('hex')}`);
        if (!firstTrap) {
          firstTrap = { pass, i, pc: `0x${pc.toString(16)}`, size: f.slice.length, msg: String(err), stack: err?.stack };
        }
        if (traps >= 3) break;
      }
    }
    if (traps >= 3) break;
  }
  const wallMs = Number((performance.now() - t0).toFixed(2));
  const st = c.getStats();
  const hs = c.heapStats();
  console.log(`[Z3-W502-DIAG] label=${label} wall_ms=${wallMs} compiled=${compiled} traps=${traps} marker_mismatches=${markerMismatches} dup_marker_leaks=${dupMarkerLeaks} verify_vs_ref_diffs=${verifyVsRefDiffs} maps=${hs.reservedMaps} map_bytes=${hs.reservedBytes} stats=${JSON.stringify(st)}`);
  if (firstTrap) console.log(`[Z3-W502-FIRST-TRAP] ${JSON.stringify(firstTrap)}`);
  if (firstMarker) console.log(`[Z3-W502-FIRST-MARKER] ${JSON.stringify(firstMarker)}`);
  return { wallMs, traps, markerMismatches, dupMarkerLeaks, verifyVsRefDiffs, markerMap, st, c };
}

const offChurn32 = runPass('off_churn_mem32', { useReuse: false, baseFlags: BASE_FLAGS_MEM32, verify: false, cap: 4096, maxPerPass: allFuncs.length });
const recOnly32 = runPass('on_record_only_mem32_cap16384', { useReuse: true, baseFlags: BASE_FLAGS_MEM32, verify: false, read: false, write: true, cap: 16384, maxPerPass: allFuncs.length });
const tplRecOnly8k = runPass('tpl_rec_only_mem32_cap8192', { useReuse: true, baseFlags: BASE_FLAGS_MEM32, verify: false, read: false, write: true, tpl: true, tplOnly: true, cap: 8192, maxPerPass: allFuncs.length });
const onChurn32 = runPass('on_churn_mem32_cap4096', { useReuse: true, baseFlags: BASE_FLAGS_MEM32, verify: false, cap: 4096, maxPerPass: allFuncs.length });
const onTpl32 = runPass('on_template_mem32_cap4096', { useReuse: true, baseFlags: BASE_FLAGS_MEM32, verify: false, tpl: true, cap: 4096, maxPerPass: allFuncs.length });
const onTplOnly32 = runPass('on_template_only_mem32_cap4096', { useReuse: true, baseFlags: BASE_FLAGS_MEM32, verify: false, tpl: true, tplOnly: true, cap: 4096, maxPerPass: allFuncs.length });
const onTplOnly8k = runPass('on_template_only_mem32_cap8192', { useReuse: true, baseFlags: BASE_FLAGS_MEM32, verify: false, tpl: true, tplOnly: true, cap: 8192, maxPerPass: allFuncs.length });
const verTpl32 = runPass('verify_template_mem32', { useReuse: true, baseFlags: BASE_FLAGS_MEM32, verify: false, tpl: true, tplVerify: true, cap: 4096, maxPerPass: 600, refMarkers: offChurn32.markerMap });
const verTpl64 = runPass('verify_template_mem64', { useReuse: true, baseFlags: BASE_FLAGS_MEM64, verify: false, tpl: true, tplVerify: true, cap: 4096, maxPerPass: 600 });
const ver32 = runPass('verify_markers_mem32', { useReuse: true, baseFlags: BASE_FLAGS_MEM32, verify: true, cap: 4096, maxPerPass: 600, refMarkers: offChurn32.markerMap });
const ver64 = runPass('verify_markers_mem64', { useReuse: true, baseFlags: BASE_FLAGS_MEM64, verify: true, cap: 4096, maxPerPass: 600 });

console.log(`[Z3-W502-SUMMARY] off_traps=${offChurn32.traps} rec_only_traps=${recOnly32.traps} on_traps=${onChurn32.traps} tpl_traps=${onTpl32.traps} tpl_only_traps=${onTplOnly32.traps} vertpl32_traps=${verTpl32.traps} vertpl64_traps=${verTpl64.traps} ver32_traps=${ver32.traps} ver64_traps=${ver64.traps} off_ms=${offChurn32.wallMs} rec_only_ms=${recOnly32.wallMs} fe_on_ms=${onChurn32.wallMs} tpl_on_ms=${onTpl32.wallMs} tpl_only_ms=${onTplOnly32.wallMs}`);
assert.equal(offChurn32.traps, 0, `off_churn_mem32 trapped ${offChurn32.traps} times!`);
assert.equal(recOnly32.traps, 0, `on_record_only_mem32_cap16384 trapped ${recOnly32.traps} times!`);
assert.equal(recOnly32.st.lookups, 0, 'record-only must perform 0 lookups');
assert.equal(recOnly32.st.hits, 0, 'record-only must have 0 hits');
assert.equal(tplRecOnly8k.traps, 0, `tpl_rec_only_mem32_cap8192 trapped ${tplRecOnly8k.traps} times!`);
assert.equal(tplRecOnly8k.st.tpl_hits, 0, 'tpl_rec_only must have 0 template hits');
assert(tplRecOnly8k.st.tpl_recorded > 0 && tplRecOnly8k.st.tpl_live_bytes > 0, 'tpl_rec_only must record templates and track live bytes');
assert.equal(onChurn32.traps, 0, `on_churn_mem32_cap4096 trapped ${onChurn32.traps} times!`);
assert.equal(onChurn32.st.inv_ok, 1, 'on_churn_mem32_cap4096 internal invariants failed');
assert.equal(onTpl32.traps, 0, `on_template_mem32_cap4096 trapped ${onTpl32.traps} times!`);
assert.equal(onTpl32.st.inv_ok, 1, 'on_template_mem32_cap4096 internal invariants failed');
assert(onTpl32.st.tpl_recorded > 0, `expected tpl_recorded > 0, got ${onTpl32.st.tpl_recorded}`);
assert(onTpl32.st.tpl_evictions > 0, `expected cap4096 churn evictions > 0, got ${onTpl32.st.tpl_evictions}`);
assert.equal(onTpl32.st.codegen_saved, onTpl32.st.tpl_hits, 'tpl codegen_saved must equal tpl_hits');
assert.equal(onTplOnly32.traps, 0, `on_template_only_mem32_cap4096 trapped ${onTplOnly32.traps} times!`);
assert.equal(onTplOnly32.st.lookups, 0, 'tpl_only must perform 0 FE lookups');
assert.equal(onTplOnly32.st.recorded, 0, 'tpl_only must perform 0 FE records');
assert(onTplOnly32.st.tpl_recorded > 0, `expected tpl_only recorded > 0, got ${onTplOnly32.st.tpl_recorded}`);
assert(onTplOnly32.st.tpl_evictions > 0, `expected tpl_only cap4096 churn evictions > 0, got ${onTplOnly32.st.tpl_evictions}`);
assert.equal(onTplOnly32.st.codegen_saved, onTplOnly32.st.tpl_hits, 'tpl_only codegen_saved must equal tpl_hits');
assert.equal(onTplOnly8k.traps, 0, `on_template_only_mem32_cap8192 trapped ${onTplOnly8k.traps} times!`);
assert(onTplOnly8k.st.tpl_hits > 0 && onTplOnly8k.st.tpl_p2_peeks > 0 && onTplOnly8k.st.codegen_saved === onTplOnly8k.st.tpl_hits, 'tpl_only_8k must save codegen per hit and skip status-5 decodes via P2-peek');
// Z3 W502o: Full 7,039-template / 10-ELF cross-instance Z3TPL001 v2 export/import stress + verify
{
  const te0 = performance.now();
  const wire8k = onTplOnly8k.c.exportTplWire();
  const exp8kMs = performance.now() - te0;
  assert(wire8k.length > 40, `expected non-empty 8k wire, got ${wire8k.length}`);
  const w8Dv = new DataView(wire8k.buffer, wire8k.byteOffset, wire8k.byteLength);
  const w8Ver = w8Dv.getUint32(8, true);
  const w8Cnt = w8Dv.getUint32(12, true);
  const w8Pool = w8Ver === 2 ? w8Dv.getUint32(40, true) : 0;
  const xi = makeCompiler(reuseMod);
  xi.ctrl(0, 1n, 8192);
  xi.ctrl(2, 0n, 0);
  xi.ctrl(10, 0n, 1);
  xi.ctrl(11, 0n, 1 | 2 | 4); // enable + byte-exact verify + template_only
  const ti0 = performance.now();
  const imp8kOk = xi.importTplWire(wire8k);
  const imp8kMs = performance.now() - ti0;
  assert(imp8kOk, `xinst_8k import failed (rej=${xi.getStats().tpl_imp_rej})`);
  const verifyWork = [...synthFuncs, ...allFuncs.slice(0, 600)];
  const xBiases = new Map();
  let xNext = 0x7fff30000000n;
  for (const p of elfSet) { xBiases.set(p, xNext); xNext += 0x01000000n; }
  for (const sf of synthFuncs) { xBiases.set(sf.label, xNext); xNext += 0x01000000n; }
  let xTraps = 0;
  for (let i = 0; i < verifyWork.length; ++i) {
    const f = verifyWork[i];
    const bias = xBiases.get(f.label);
    const pc = bias + BigInt(f.vaddr);
    try {
      xi.compileSlice(pc, f.slice, BASE_FLAGS_MEM32 | REUSE_FLAG, f.synth ? null : (reqP2 => {
        const p2Vaddr = Number(reqP2 - bias);
        if (p2Vaddr >= f.seg.pVaddr && p2Vaddr < f.seg.pVaddr + f.seg.pFilesz) {
          const off = f.seg.pOffset + (p2Vaddr - f.seg.pVaddr);
          return f.buf.subarray(off, off + Math.min(4096, f.seg.pFilesz - (p2Vaddr - f.seg.pVaddr)));
        }
        return null;
      }));
    } catch { ++xTraps; }
  }
  const xSt = xi.getStats();
  assert.equal(xTraps, 0, 'xinst_8k trapped');
  assert.equal(xSt.imported, onTplOnly8k.st.tpl_live_count, 'xinst_8k imported != live_count');
  assert(xSt.tpl_hits > 0 && xSt.tpl_verify_exact === xSt.tpl_hits && xSt.tpl_verify_mismatch === 0,
    `xinst_8k verify mismatch: hits=${xSt.tpl_hits} exact=${xSt.tpl_verify_exact} mis=${xSt.tpl_verify_mismatch}`);
  console.log(`[PASS] Z3 W502o XInst8kStress: ver=${w8Ver} entries=${w8Cnt} pool=${w8Pool} live_bytes=${onTplOnly8k.st.tpl_live_bytes} wire_bytes=${wire8k.length} exp_ms=${exp8kMs.toFixed(1)} imp_ms=${imp8kMs.toFixed(1)} hits=${xSt.tpl_hits} peeks=${xSt.tpl_p2_peeks} verify=${xSt.tpl_verify_exact}/${xSt.tpl_hits} traps=0`);
}
assert.equal(verTpl32.traps, 0, 'verify_template_mem32 trapped');
assert(verTpl32.st.tpl_hits > 0, `expected verify_template_mem32 tpl_hits > 0, got ${verTpl32.st.tpl_hits}`);
assert.equal(verTpl32.st.tpl_verify_mismatch, 0, `verify_template_mem32 byte mismatch: ${verTpl32.st.tpl_verify_mismatch}`);
assert.equal(verTpl32.st.tpl_verify_exact, verTpl32.st.tpl_hits, 'verify_template_mem32 exact != hits');
assert.equal(verTpl32.verifyVsRefDiffs, 0, 'verify_template_mem32 markers differ from OFF reference');
assert.equal(verTpl64.traps, 0, 'verify_template_mem64 trapped');
assert(verTpl64.st.tpl_hits > 0, `expected verify_template_mem64 tpl_hits > 0, got ${verTpl64.st.tpl_hits}`);
assert.equal(verTpl64.st.tpl_verify_mismatch, 0, `verify_template_mem64 byte mismatch: ${verTpl64.st.tpl_verify_mismatch}`);
assert.equal(verTpl64.st.tpl_verify_exact, verTpl64.st.tpl_hits, 'verify_template_mem64 exact != hits');
assert.equal(ver32.traps, 0, 'verify_markers_mem32 trapped');
assert.equal(ver32.st.verify_mismatch, 0, 'verify_markers_mem32 byte mismatch');
assert.equal(ver32.dupMarkerLeaks, 0, 'verify_markers_mem32 duplicate marker leak (128 vs 64)');
assert.equal(ver32.verifyVsRefDiffs, 0, 'verify_markers_mem32 markers differ from OFF reference');
assert.equal(ver64.traps, 0, 'verify_markers_mem64 trapped');
assert.equal(ver64.st.verify_mismatch, 0, 'verify_markers_mem64 byte mismatch');
assert.equal(ver64.dupMarkerLeaks, 0, 'verify_markers_mem64 duplicate marker leak (128 vs 64)');
console.log(`[PASS] Z3 W502 EvictionChurnAndVerifyMarkers: off_ms=${offChurn32.wallMs} rec_only_ms=${recOnly32.wallMs} tpl_rec_only_ms=${tplRecOnly8k.wallMs} tpl_rec_only_bytes=${tplRecOnly8k.st.tpl_live_bytes} tpl_rec_only_cnt=${tplRecOnly8k.st.tpl_live_count} fe_on_ms=${onChurn32.wallMs} tpl_on_ms=${onTpl32.wallMs} tpl_only_ms=${onTplOnly32.wallMs} tpl_only_8k_ms=${onTplOnly8k.wallMs} tpl_only_8k_hits=${onTplOnly8k.st.tpl_hits} tpl_only_8k_saved=${onTplOnly8k.st.codegen_saved} tpl_only_8k_peeks=${onTplOnly8k.st.tpl_p2_peeks} tpl_only_8k_bytes=${onTplOnly8k.st.tpl_live_bytes} tpl_only_8k_d0sub=${JSON.stringify(onTplOnly8k.st.tpl_d0_sub)} tpl_only_saved=${onTplOnly32.st.codegen_saved} tpl_only_hits=${onTplOnly32.st.tpl_hits} tpl_only_rec=${onTplOnly32.st.tpl_recorded} tpl_only_decl=${onTplOnly32.st.tpl_declines} codegen_calls_saved=${onTpl32.st.codegen_saved} tpl_hits=${onTpl32.st.tpl_hits} tpl_recorded=${onTpl32.st.tpl_recorded} tpl_declines=${onTpl32.st.tpl_declines} tpl_ver32=${verTpl32.st.tpl_verify_exact}/${verTpl32.st.tpl_hits} tpl_ver64=${verTpl64.st.tpl_verify_exact}/${verTpl64.st.tpl_hits} mem32_churn_hits=${onChurn32.st.hits} mem32_churn_evictions=${onChurn32.st.evictions} ver32_exact=${ver32.st.verify_exact}/${ver32.st.hits} ver32_p2_hits=${ver32.st.p2_hits} ver32_vs_off_diffs=${ver32.verifyVsRefDiffs} ver64_exact=${ver64.st.verify_exact}/${ver64.st.hits} ver64_p2_hits=${ver64.st.p2_hits} dup_marker_leaks=0 traps=0`);
