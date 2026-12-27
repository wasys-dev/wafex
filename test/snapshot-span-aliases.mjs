#!/usr/bin/env node
// SPDX-License-Identifier: MIT
// Z3 W298: Standalone fail-closed live JS/Wasm gate for VerifiedSpan/VerifiedSpan2
// DeltaLocal aliasing and Perms=2 (W-only) -> Read isolation across scalar, vector,
// NT-vector, pair-load, and inline-TLB paths.
//
// Usage:
//   node test/snapshot-span-aliases.mjs --pkg <pkgDir> [--out <jsonPath>]
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import { pathToFileURL } from 'node:url';



const FRAME = 0x40000n;
const OFF_RIP = 24;
const OFF_GPR = 32;
const OFF_XMM = 448;
const OFF_FAULT = 1808;
const OFF_PCACHE = 3256;
const OFF_EPOCH = 3264;
const OFF_BUDGET = 4112;
const VEC_SCRATCH = Number(FRAME) + 4208;
const PAGE_CACHE_BASE = 0x100000;
const PAGE_CACHE_MASK = 524256;
const ENTRY_GUEST_PAGE = 128;
const ENTRY_PERMS = 144;
const ENTRY_HOST_DELTA = 152;
const HOST_P1 = Number(FRAME) + 0x2000;
const HOST_P2 = Number(FRAME) + 0x3000;
const EPOCH = 1n;

const P1_SENTINEL = 0x1122334455667788n;
const P2_POISON = 0xBAD0BAD0BAD0BAD0n;
const XMM0_SENTINEL = 0xDEADBEEFCAFEC0DEn;
const RAX_SENTINEL = 0x1111111111111111n;
const RBX_SENTINEL = 0x3333333333333333n;
const RSI_SENTINEL = 0x4444444444444444n;

function uleb(n) { const out = []; do { let b = n & 0x7f; n >>>= 7; if (n) b |= 0x80; out.push(b); } while (n); return out; }
function sleb(n) { const out = []; while (true) { const b = n & 0x7f; n >>= 7; if ((n === 0 && (b & 0x40) === 0) || (n === -1 && (b & 0x40) !== 0)) { out.push(b); return out; } out.push(b | 0x80); } }
function readUleb(buf, pos) { let v = 0, s = 0; while (true) { const b = buf[pos++]; v |= (b & 0x7f) << s; if (!(b & 0x80)) return [v, pos]; s += 7; } }

function patchMem32ImportShared(bytes) {
  const out = [bytes.subarray(0, 8)];
  let pos = 8;
  while (pos < bytes.length) {
    const id = bytes[pos++], [sz, ps] = readUleb(bytes, pos), sec = bytes.subarray(ps, ps + sz);
    pos = ps + sz;
    if (id !== 2) { out.push(Buffer.from([id, ...uleb(sz)]), sec); continue; }
    let sp = 0; const [cnt, ns] = readUleb(sec, sp); sp = ns;
    const body = [Buffer.from(uleb(cnt))];
    for (let i = 0; i < cnt; i++) {
      const [ml, m0] = readUleb(sec, sp); body.push(sec.subarray(sp, m0 + ml)); sp = m0 + ml;
      const [fl, f0] = readUleb(sec, sp); body.push(sec.subarray(sp, f0 + fl)); sp = f0 + fl;
      const k = sec[sp++]; body.push(Buffer.from([k]));
      if (k === 0) { const [, x] = readUleb(sec, sp); body.push(sec.subarray(sp, x)); sp = x; }
      else if (k === 1) { const [, x] = readUleb(sec, sp + 1); body.push(sec.subarray(sp, x)); sp = x; }
      else if (k === 2) {
        const flags = sec[sp++], [mn, p1] = readUleb(sec, sp), [mx, p2] = readUleb(sec, p1);
        body.push(Buffer.from([flags | 0x03, ...uleb(mn), ...uleb(mx)])); sp = p2;
      } else if (k === 3) { body.push(sec.subarray(sp, sp + 2)); sp += 2; }
    }
    const nb = Buffer.concat(body);
    out.push(Buffer.from([id, ...uleb(nb.length)]), nb);
  }
  return Buffer.concat(out);
}

function hashSlot(va) {
  return PAGE_CACHE_BASE + Number(((va >> 7n) ^ (va >> 21n)) & BigInt(PAGE_CACHE_MASK));
}
function setPageEntry(dv, va, hostBase, perm, epoch = EPOCH) {
  const e = hashSlot(va);
  dv.setBigUint64(e + ENTRY_GUEST_PAGE, va, true);
  dv.setBigUint64(e + ENTRY_PERMS, (epoch << 32n) | BigInt(perm), true);
  dv.setBigInt64(e + ENTRY_HOST_DELTA, BigInt(hostBase) - va, true);
}

function buildVecBridge(mem, loadSpan, storeSpan, wasm32) {
  const sec = (id, body) => [id, ...uleb(body.length), ...body];
  const str = (s) => [...uleb(s.length), ...Buffer.from(s)];
  const memLimits = wasm32 ? [0x03, ...uleb(512), ...uleb(65536)] : [0x05, ...uleb(128), ...uleb(128)];
  const typeSec = sec(1, [4, 0x60, 3, 0x7e, 0x7e, 0x7f, 0, 0x60, 3, 0x7e, 0x7e, 0x7f, 1, 0x7b, 0x60, 3, 0x7e, 0x7e, 0x7f, 0, 0x60, 4, 0x7e, 0x7b, 0x7e, 0x7f, 0]);
  const impSec = sec(2, [3, ...str('env'), ...str('memory'), 2, ...memLimits, ...str('env'), ...str('js_load'), 0, 0, ...str('env'), ...str('js_store'), 0, 2]);
  const fnSec = sec(3, [2, 1, 3]);
  const expSec = sec(7, [2, ...str('load_vec'), 0, 2, ...str('store_vec'), 0, 3]);
  const sc = wasm32 ? [0x41, ...sleb(VEC_SCRATCH)] : [0x42, ...sleb(VEC_SCRATCH)];
  const loadBody = [0, 0x20, 0, 0x20, 1, 0x20, 2, 0x10, 0, ...sc, 0xfd, 0x00, 0x00, 0x00, 0x0b];
  const storeBody = [0, ...sc, 0x20, 1, 0xfd, 0x0b, 0x00, 0x00, 0x20, 0, 0x20, 2, 0x20, 3, 0x10, 1, 0x0b];
  const codeSec = sec(10, [2, ...uleb(loadBody.length), ...loadBody, ...uleb(storeBody.length), ...storeBody]);
  const wasm = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, ...typeSec, ...impSec, ...fnSec, ...expSec, ...codeSec]);
  return new WebAssembly.Instance(new WebAssembly.Module(wasm), {
    env: {
      memory: mem,
      js_load(addr, _f, width) {
        const u8b = new Uint8Array(mem.buffer, VEC_SCRATCH, 16); u8b.fill(0);
        const b = loadSpan(addr, width); if (b) for (let i = 0; i < b.length && i < 16; i++) u8b[i] = b[i];
      },
      js_store(addr, _f, width) { storeSpan(addr, new Uint8Array(mem.buffer, VEC_SCRATCH, 16).slice(0, Number(width))); },
    },
  }).exports;
}

// Each case:
//   mode = 'wonly_fault': rdi starts on P2 (Perms=2 W-only); reading P2 MUST fault (no Perms=2->Read leak).
//   mode = 'p1_no_alias': rdi starts on P1 (Perms=3 RW, seeded P1_SENTINEL), rsi starts on P2 (Perms=2 W-only
//                         or Perms=3 RW depending on p2Perm, seeded P2_POISON). Final load from [rdi] MUST
//                         see P1_SENTINEL (never P2_POISON!) and MUST NOT fault.
const CASES = [
  {
    name: 'A_rw_then_scalar_st_p2_then_ld_p1',
    hex: '8b078947044088b700100000488b17c3', // mov eax,[rdi]; mov [rdi+4],eax; mov [rdi+0x1000],sil; mov rdx,[rdi]; ret
    mode: 'p1_no_alias', p2Perm: 2, checkReg: 'rdx',
  },
  {
    name: 'B_rw_then_st_rsi_p2_then_ld_rdi_p1',
    hex: '488b0748894708488906488b17c3', // mov rax,[rdi]; mov [rdi+8],rax; mov [rsi],rax; mov rdx,[rdi]; ret
    mode: 'p1_no_alias', p2Perm: 2, checkReg: 'rdx',
  },
  {
    name: 'C_vec_rw_then_movups_st_p2_then_vld_p1',
    hex: '0f100f0f11070f11060f1017c3', // movups xmm1,[rdi]; movups [rdi],xmm0; movups [rsi],xmm0; movups xmm2,[rdi]; ret
    mode: 'p1_no_alias', p2Perm: 2, checkReg: 'xmm2',
  },
  {
    name: 'D_vec_rw_then_movntps_p2_then_vld_p1',
    hex: '0f100f0f11070f2b060f1017c3', // movups xmm1,[rdi]; movups [rdi],xmm0; movntps [rsi],xmm0; movups xmm2,[rdi]; ret
    mode: 'p1_no_alias', p2Perm: 2, checkReg: 'xmm2',
  },
  {
    name: 'E_vec_ld_p1_then_p2_bucket_then_ld_p1',
    hex: '0f100f0f105f100f101e0f1017c3', // movups xmm1,[rdi]; movups xmm3,[rdi+16]; movups xmm3,[rsi]; movups xmm2,[rdi]; ret
    mode: 'p1_no_alias', p2Perm: 3, checkReg: 'xmm2',
  },
  {
    name: 'F_pair_ld_p1_then_p2_then_ld_p1',
    hex: '488b07488b5f08488b06488b5e08488b17c3', // pair ld [rdi]; pair ld [rsi]; mov rdx,[rdi]; ret
    mode: 'p1_no_alias', p2Perm: 3, checkReg: 'rdx',
  },
  {
    name: 'G_z3_w271_st1_then_ld1_wonly_loop',
    hex: '4088374883c701480fb657ff48ffc975efc3', // loop: mov [rdi],sil; add rdi,1; movzx rdx,[rdi-1]; dec rcx; jnz
    mode: 'wonly_fault', p2Perm: 2, checkReg: 'rdx', forbiddenVal: 0x44n,
  },
  {
    name: 'H_z3_w271_st4_then_ld4_wonly_loop',
    hex: '89374883c7048b57fcffc975f3c3', // loop: mov [rdi],esi; add rdi,4; mov edx,[rdi-4]; dec rcx; jnz
    mode: 'wonly_fault', p2Perm: 2, checkReg: 'rdx', forbiddenVal: 0x44444444n,
  },
  {
    name: 'I_scalar_gpr2_wonly_then_ld',
    hex: '48890748895f0885c974029090488b174883c7204c39c775e7c3', // L6 pure-store -> read on P2
    mode: 'wonly_fault', p2Perm: 2, checkReg: 'rdx', forbiddenVal: RAX_SENTINEL,
  },
  {
    name: 'J_vec_nt_pair_p2_then_vld_p1',
    hex: '0f100f0f1107660fe706660fe746100f1017c3', // movups xmm1,[rdi]; movups [rdi],xmm0; movntdq [rsi],xmm0; movntdq [rsi+16],xmm0; movups xmm2,[rdi]; ret
    mode: 'p1_no_alias', p2Perm: 2, checkReg: 'xmm2',
  },
  {
    name: 'K_rw_span_then_z3_w271_scalar_loop_alias',
    hex: '8b078947044088b7001000008b57004883c704ffc975ebc3', // RW [rdi] + scalar store [rdi+0x1000] + read [rdi] loop
    mode: 'p1_no_alias', p2Perm: 2, checkReg: 'rdx',
  },
  {
    name: 'L_movdqa_st_rw_then_st_p2_then_ld_p1',
    hex: '660f6f0f660f7f07660f7f06660f6f17c3', // movdqa xmm1,[rdi]; movdqa [rdi],xmm0; movdqa [rsi],xmm0; movdqa xmm2,[rdi]; ret
    mode: 'p1_no_alias', p2Perm: 2, checkReg: 'xmm2',
  },
];

async function runGate(pkgDir) {
  const compBytes = fs.readFileSync(path.join(pkgDir, 'compiler.wasm'));
  const compSha = crypto.createHash('sha256').update(compBytes).digest('hex');
  const mod = await import(pathToFileURL(path.join(pkgDir, 'snapshot-compiler.mjs')).href);
  const wm = await WebAssembly.compile(compBytes);

  const report = {
    schema: 'z3-w296-verified-span-gate-v1',
    pkg_dir: pkgDir,
    compiler_sha256: compSha,
    passed: 0,
    failed: 0,
    total: 0,
    invalid_wasm: 0,
    failures: [],
    cases: [],
  };

  for (const [arch, w32] of [['w64', false], ['w32', true]]) {
    const co = { dispatch: true, memoryProvider: 'external', profile: 'general' };
    if (w32) { co.sharedMemory = true; co.mem32Table32 = true; }
    const sc = await mod.createSnapshotCompiler(wm, co);
    const pages = w32 ? 65536 : 128;
    const P1 = w32 ? 0x00200000n : 0x7fff00010000n;
    const P2 = P1 + 0x1000n;

    // 1) WebAssembly.validate() sweep with inlineTlb=false (no runtime execution needed).
    for (const c of CASES) {
      const res = sc.compile(0x401000n, Buffer.from(c.hex, 'hex'), 64, pages, { hoistFastMem: true, multiblock: true, inlineTlb: false });
      const raw = w32 ? patchMem32ImportShared(res.block) : res.block;
      report.total++;
      const ok = WebAssembly.validate(raw);
      if (ok) report.passed++;
      else {
        report.failed++;
        report.invalid_wasm++;
        report.failures.push(`${arch}_itlb0_${c.name}: INVALID_WASM`);
      }
    }

    // 2) Live runtime execution sweep with inlineTlb=true.
    for (const c of CASES) {
      const res = sc.compile(0x401000n, Buffer.from(c.hex, 'hex'), 64, pages, { hoistFastMem: true, multiblock: true, inlineTlb: true });
      const raw = w32 ? patchMem32ImportShared(res.block) : res.block;
      report.total++;
      if (!WebAssembly.validate(raw)) {
        report.failed++;
        report.invalid_wasm++;
        report.failures.push(`${arch}_itlb1_${c.name}: INVALID_WASM`);
        continue;
      }
      const bm = await WebAssembly.compile(raw);
      const mem = w32
        ? new WebAssembly.Memory({ initial: 65536, maximum: 65536, shared: true })
        : new WebAssembly.Memory({ initial: 128n, maximum: 128n, address: 'i64' });
      const dv = new DataView(mem.buffer);

      // Seed P1 and P2 backing memory with distinct values!
      dv.setBigUint64(HOST_P1, P1_SENTINEL, true);
      dv.setBigUint64(HOST_P1 + 8, P1_SENTINEL, true);
      dv.setBigUint64(HOST_P1 + 16, P1_SENTINEL, true);
      dv.setBigUint64(HOST_P2, P2_POISON, true);
      dv.setBigUint64(HOST_P2 + 8, P2_POISON, true);
      dv.setBigUint64(HOST_P2 + 16, P2_POISON, true);

      if (c.mode === 'wonly_fault') {
        setPageEntry(dv, P1, HOST_P1, 2, EPOCH); // P1 itself is W-only Perms=2!
        setPageEntry(dv, P2, HOST_P2, 2, EPOCH);
      } else {
        setPageEntry(dv, P1, HOST_P1, 3, EPOCH); // P1 is RW Perms=3
        setPageEntry(dv, P2, HOST_P2, c.p2Perm, EPOCH);
      }

      dv.setBigUint64(Number(FRAME) + OFF_RIP, 0x401000n, true);
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 7 * 8, P1, true); // rdi
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 6 * 8, c.mode === 'wonly_fault' ? RSI_SENTINEL : P2, true); // rsi
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 8 * 8, P1 + 32n, true); // r8
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 1 * 8, 1n, true); // rcx
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 0 * 8, RAX_SENTINEL, true);
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 2 * 8, 0n, true); // rdx
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 3 * 8, RBX_SENTINEL, true);
      dv.setBigUint64(Number(FRAME) + OFF_XMM + 0, XMM0_SENTINEL, true);
      dv.setBigUint64(Number(FRAME) + OFF_PCACHE, BigInt(PAGE_CACHE_BASE), true);
      dv.setBigUint64(Number(FRAME) + OFF_EPOCH, (EPOCH << 32n) | 1n, true);
      dv.setUint32(Number(FRAME) + OFF_BUDGET, 50000, true);

      const calls = [];
      let dataFault = 0;
      const bridge = buildVecBridge(
        mem,
        (addr) => {
          calls.push(`VLD(0x${addr.toString(16)})`);
          if (c.mode === 'wonly_fault' || addr === P2) {
            dataFault = 1;
            dv.setUint8(Number(FRAME) + OFF_FAULT, 1);
            return null;
          }
          const out = new Uint8Array(16);
          const d2 = new DataView(out.buffer);
          d2.setBigUint64(0, P1_SENTINEL, true);
          d2.setBigUint64(8, P1_SENTINEL, true);
          return out;
        },
        () => { calls.push('VST'); },
        w32
      );
      const env = {
        memory: mem,
        WafexMemoryLoad: (addr) => {
          // Trailing `ret` reads from rsp=0; only treat >= P1 loads as guest data faults.
          if (addr < P1) { calls.push('RET_LD'); dv.setUint8(Number(FRAME) + OFF_FAULT, 1); return 0n; }
          calls.push(`LD(0x${addr.toString(16)})`);
          if (c.mode === 'wonly_fault' || addr === P2) {
            dataFault = 1;
            dv.setUint8(Number(FRAME) + OFF_FAULT, 1);
            return 0n;
          }
          return P1_SENTINEL;
        },
        WafexMemoryStore: () => { calls.push('ST'); return 0; },
        WafexMemoryAtomic: () => { calls.push('AT'); dataFault = 1; dv.setUint8(Number(FRAME) + OFF_FAULT, 1); return 0n; },
        WafexMemoryLoadVector: bridge.load_vec,
        WafexMemoryStoreVector: bridge.store_vec,
        WafexFastMemProbeReadSpan: () => { calls.push('PR_R'); return 0n; },
        WafexFastMemProbeWriteSpan: () => { calls.push('PR_W'); return 0n; },
      };
      const impObj = {};
      for (const imp of WebAssembly.Module.imports(bm)) {
        impObj[imp.module] ??= {};
        impObj[imp.module][imp.name] = env[imp.name] ?? (() => 0);
      }
      const inst = await WebAssembly.instantiate(bm, impObj);
      inst.exports.run(FRAME);

      const fault = dv.getUint8(Number(FRAME) + OFF_FAULT);
      const rdx = dv.getBigUint64(Number(FRAME) + OFF_GPR + 2 * 8, true);
      const xmm2 = dv.getBigUint64(Number(FRAME) + OFF_XMM + 32, true);
      const got = c.checkReg === 'xmm2' ? xmm2 : rdx;
      let ok = true;
      let reason = 'OK';
      if (c.mode === 'wonly_fault') {
        if (c.forbiddenVal !== undefined && got === c.forbiddenVal) {
          ok = false; reason = `WONLY_READ_LEAK(got=0x${got.toString(16)})`;
        } else if (dataFault === 0) {
          ok = false; reason = `WONLY_NO_DATA_FAULT(got=0x${got.toString(16)},calls=${calls.join(',')})`;
        }
      } else {
        if (got === P2_POISON) { ok = false; reason = `P2_ALIAS_LEAK(got=0x${got.toString(16)})`; }
        else if (dataFault !== 0) { ok = false; reason = `SPURIOUS_DATA_FAULT(calls=${calls.join(',')})`; }
      }
      if (ok) report.passed++;
      else {
        report.failed++;
        report.failures.push(`${arch}_itlb1_${c.name}: ${reason}`);
      }
      report.cases.push({ arch, name: c.name, mode: c.mode, ok, fault, dataFault, got: `0x${got.toString(16)}`, reason, calls });
    }
  }
  return report;
}

function parseArgs(argv) {
  const o = { pkg: '', out: '' };
  for (let i = 2; i < argv.length; i++) {
    const a = argv[i];
    if (a.startsWith('--pkg=')) o.pkg = a.slice(6);
    else if (a === '--pkg') o.pkg = argv[++i];
    else if (a.startsWith('--out=')) o.out = a.slice(6);
    else if (a === '--out') o.out = argv[++i];
    else throw new Error(`unknown arg: ${a}`);
  }
  return o;
}

async function main() {
  const o = parseArgs(process.argv);
  if (!o.pkg) throw new Error('Usage: --pkg <pkgDir> [--out <jsonPath>]');
  const rep = await runGate(o.pkg);
  if (o.out) fs.writeFileSync(o.out, JSON.stringify(rep, null, 2) + '\n');
  if (rep.failed > 0) {
    console.log(`Z3_W296_GATE_FAIL passed=${rep.passed}/${rep.total} failed=${rep.failed} invalid=${rep.invalid_wasm}`);
    for (const f of rep.failures) console.log(`  - ${f}`);
    process.exit(1);
  }
  console.log(`Z3_W296_GATE_OK passed=${rep.passed}/${rep.total} failed=0 invalid=0`);
}

main().catch((e) => { console.error(e); process.exit(1); });
