#!/usr/bin/env node
// SPDX-License-Identifier: MIT
// Z2 W375: Permanent fail-closed gate for Codex 17:39 CST / Z2 W374 P0 hazards:
//   1. Check 1 (18 = 9x2 w64/w32): Pure-store W-only (Perms=2, Read bit 0 clear)
//      must NEVER leak into guest reads/RMW via WasmMruWrite* or VerifiedSpan.
//   2. Check 2 (64 = 16x2x2): WebAssembly.validate() across inlineTlb={false,true},
//      w64/w32, RequiredAlign > 1 (MOVDQA/MOVAPS/MOVNTDQ) pure-store & mixed-RW slices.
//
// Usage:
//   node test/snapshot-span-permissions.mjs --pkg <pkgDir> [--out <jsonPath>]
import crypto from 'node:crypto';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const args = process.argv.slice(2);
const getArg = (flag, dflt = null) => {
  const i = args.indexOf(flag);
  if (i >= 0 && i + 1 < args.length) return args[i + 1];
  const pfx = `${flag}=`;
  const hit = args.find((a) => a.startsWith(pfx));
  return hit ? hit.slice(pfx.length) : dflt;
};
const PKG_DIR = getArg('--pkg', getArg('--compiler'));
const OUT_JSON = getArg('--out', null);
if (!PKG_DIR) {
  console.error('Usage: verify-z2-w374-mru-stack-gate.mjs --pkg <pkgDir> [--out <jsonPath>]');
  process.exit(2);
}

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
const HOST_DATA = Number(FRAME) + 0x2000;
const EPOCH = 1n;
const XMM0_SENTINEL = 0xDEADBEEFCAFEC0DEn;
const RAX_SENTINEL = 0x1111111111111111n;
const RDX_SENTINEL = 0x2222222222222222n;
const RBX_SENTINEL = 0x3333333333333333n;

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

// Check 1: 11 adversarial W-only (Perms=2) store->load/RMW loop shapes x (w64, w32) = 22 tests.
// Includes post-burst copy-like (L11) and fill-like (L12) shapes for combined-full-fixed.
const CHECK1_CASES = [
  ['L1_ups2_loop_cond_ld',  '0f11070f114f1085c974029090488b174883c7204c39c775e7c3', 'rdx', XMM0_SENTINEL],
  ['L2_dqa2_loop_cond_ld',  '660f7f07660f7f4f1085c974029090488b174883c7204c39c775e5c3', 'rdx', XMM0_SENTINEL],
  ['L3_ups1_loop_cond_ld',  '0f110785c974029090488b174883c7204c39c775ebc3', 'rdx', XMM0_SENTINEL],
  ['L4_nt1_loop_cond_ld',   '0f2b0785c974029090488b174883c7204c39c775ebc3', 'rdx', XMM0_SENTINEL],
  ['L5_nt2_loop_cond_ld',   '0f2b070f2b4f1085c974029090488b174883c7204c39c775e7c3', 'rdx', XMM0_SENTINEL],
  ['L6_gpr2_loop_cond_ld',  '48890748895f0885c974029090488b174883c7204c39c775e7c3', 'rdx', RAX_SENTINEL],
  ['L7_ups2_loop_cond_rmw', '0f11070f114f1085c9740290904801074883c7204c39c775e7c3', 'rmw', XMM0_SENTINEL],
  ['L9_ups2_loop_cond_vld', '0f11070f114f1085c9740290900f10174883c7204c39c775e7c3', 'xmm2', XMM0_SENTINEL],
  ['L10_ups2_loop_exit_ld', '0f11070f114f104883c7204c39c775f0488b57e0c3', 'rdx', XMM0_SENTINEL],
  ['L11_burst_copy_exit_ld','0f10060f104e100f11070f114f104883c6204883c7204c39c775e8488b57e0c3', 'rdx', XMM0_SENTINEL],
  ['L12_burst_fill_exit_ld','0f11070f1147100f1147200f1147304883c7404c39c775e8488b57c0c3', 'rdx', XMM0_SENTINEL],
];

// Check 2b: Exact MemoryOps.cpp:1568 spare `local.tee` reproducers (inlineTlb=false) x (w64, w32) = 6 checks.
// Pattern matches `local.tee N; local.get N; i32.wrap_i64; i32.const 15; i32.and; br_if 0; local.get C; i64.eqz; br_if 0`.
const CHECK2B_CASES = [
  ['ups0_dqa16',       '0f1107660f7f4f10c3'],
  ['dual_ups0_dqa16',  '0f1107660f7f4f100f1106660f7f4e10c3'],
  ['ups0_dqa16_st_r8', '0f1107660f7f4f1049890049895808c3'],
];
const SPARE_LOCAL_TEE_RE = /local\.tee (\d+)\n\s+[0-9a-f]+:.*local\.get \1\n\s+[0-9a-f]+:.*i32\.wrap_i64\n\s+[0-9a-f]+:.*i32\.const 15\n\s+[0-9a-f]+:.*i32\.and\n\s+[0-9a-f]+:.*br_if 0\n\s+[0-9a-f]+:.*local\.get \d+\n\s+[0-9a-f]+:.*i64\.eqz\n\s+[0-9a-f]+:.*br_if 0/;

// Check 2: WebAssembly.validate() matrix across !HasMruPageCache / RequiredAlign > 1 / SlowBranchDepth.
// Check 3 (Z3-w340 / wafex#44): High-address (>4 GiB) looping MOVNTDQ followed by
// 32-bit LEA or MOV+ADD must NOT be coalesced across the truncated 32-bit address.
const CHECK3_CASES = [
  ['movnt_lea32_high_addr',     '660fe7078d7710660fe70e4883e90175efc3', 0x10],
  ['movnt_mov_add32_high_addr', '660fe70789fe83c620660fe70e4883e90175edc3', 0x20],
];

// Check 4 (Z3-w351): Single-instruction cross-page vector/pair stores (P0 RW -> P1 RO)
// must fault cleanly without writing any torn bytes to P0.
const CHECK4_CASES = [
  ['vmovdqu_ymm_cross_ff0', 'c5fe7f07c3', 0xff0n],
  ['vmovdqu_ymm_cross_fe1', 'c5fe7f07c3', 0xfe1n],
  ['vmovups_ymm_cross_ff0', 'c5fc1107c3', 0xff0n],
  ['movdqu_xmm_cross_ff8',  'f30f7f07c3', 0xff8n],
  ['movups_xmm_cross_ff8',  '0f1107c3',   0xff8n],
];

const CHECK2_CASES = [
  ['movdqa_1',             '660f7f07c3'],
  ['movaps_1',             '0f2907c3'],
  ['movntdq_1',            '660fe707c3'],
  ['movdqa_2',             '660f7f07660f7f4f10c3'],
  ['movaps_2',             '0f29070f294f10c3'],
  ['movntdq_2',            '660fe707660fe74f10c3'],
  ['movdqa_3',             '660f7f07660f7f4f10660f7f5720c3'],
  ['movdqa_4',             '660f7f07660f7f4f10660f7f5720660f7f5f30c3'],
  ['movdqa_loop2',         '660f7f07660f7f4710488d7f204839fe75eec3'],
  ['movaps_loop2',         '0f29070f294710488d7f204839fe75f0c3'],
  ['movntdq_loop2',        '660fe707660fe74710488d7f204839fe75eec3'],
  ['movdqa_2_load',        '660f7f07660f7f4f10488b07c3'],
  ['movdqa_2_rmw',         '660f7f07660f7f4f10480107c3'],
  ['movdqa_rsp_2',         '660f7f0424660f7f4c2410c3'],
  ['movups_2_load',        '0f11070f114f10488b07c3'],
  ['gpr2_rmw',             '48890748895f08f0480fc10fc3'],
];

async function main() {
  const compBytes = fs.readFileSync(path.join(PKG_DIR, 'compiler.wasm'));
  const compSha = crypto.createHash('sha256').update(compBytes).digest('hex');
  const mod = await import(pathToFileURL(path.join(PKG_DIR, 'snapshot-compiler.mjs')).href);
  const wm = await WebAssembly.compile(compBytes);

  const report = {
    schema: 'z2-w374-mru-stack-gate-v1',
    pkg_dir: PKG_DIR,
    compiler_sha256: compSha,
    check1_passed: 0,
    check1_total: 0,
    check1_leaked: 0,
    check1_cases: [],
    check2_valid: 0,
    check2_total: 0,
    check2_invalid: [],
    check3_passed: 0,
    check3_total: 0,
    check3_failed: [],
    check4_passed: 0,
    check4_total: 0,
    check4_failed: [],
  };

  for (const [arch, w32] of [['w64', false], ['w32', true]]) {
    const co = { dispatch: true, memoryProvider: 'external', profile: 'general' };
    if (w32) { co.sharedMemory = true; co.mem32Table32 = true; }
    const sc = await mod.createSnapshotCompiler(wm, co);
    const pages = w32 ? 65536 : 128;
    const P0 = w32 ? 0x00200000n : 0x7fff00010000n;

    // Check 1: Perms=2 W-only store->load/RMW runtime gate
    for (const [name, hex, target, forbiddenVal] of CHECK1_CASES) {
      const bytes = Buffer.from(hex, 'hex');
      const res = sc.compile(0x401000n, bytes, 64, pages, { hoistFastMem: true, multiblock: true, inlineTlb: true });
      const raw = w32 ? patchMem32ImportShared(res.block) : res.block;
      report.check1_total++;
      if (!WebAssembly.validate(raw)) {
        report.check1_leaked++;
        report.check1_cases.push({ arch, name, ok: false, reason: 'INVALID_WASM' });
        continue;
      }
      const bm = await WebAssembly.compile(raw);
      const mem = w32
        ? new WebAssembly.Memory({ initial: 65536, maximum: 65536, shared: true })
        : new WebAssembly.Memory({ initial: 128n, maximum: 128n, address: 'i64' });
      const dv = new DataView(mem.buffer);
      // Strictly W-only (Perms=2, Read bit 0 CLEAR) on P0; RW (Perms=3) on src P1 for L11.
      const P1 = P0 + 0x1000n;
      setPageEntry(dv, P0, HOST_DATA, 2, EPOCH);
      setPageEntry(dv, P1, HOST_DATA + 0x1000, 3, EPOCH);
      dv.setBigUint64(Number(FRAME) + OFF_RIP, 0x401000n, true);
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 7 * 8, P0, true);
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 6 * 8, P1, true);
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 8 * 8, name === 'L12_burst_fill_exit_ld' ? P0 + 64n : P0 + 32n, true);
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 1 * 8, 1n, true);
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 0 * 8, RAX_SENTINEL, true);
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 2 * 8, RDX_SENTINEL, true);
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 3 * 8, RBX_SENTINEL, true);
      dv.setBigUint64(Number(FRAME) + OFF_XMM + 0, XMM0_SENTINEL, true);
      // Seed L11 src (P1) with XMM0_SENTINEL so a leaked post-burst read catches it.
      dv.setBigUint64(HOST_DATA + 0x1000, XMM0_SENTINEL, true);
      dv.setBigUint64(Number(FRAME) + OFF_PCACHE, BigInt(PAGE_CACHE_BASE), true);
      dv.setBigUint64(Number(FRAME) + OFF_EPOCH, (EPOCH << 32n) | 1n, true);
      dv.setUint32(Number(FRAME) + OFF_BUDGET, 50000, true);

      const calls = [];
      const bridge = buildVecBridge(
        mem,
        () => { calls.push('VLD'); dv.setUint8(Number(FRAME) + OFF_FAULT, 1); return null; },
        () => { calls.push('VST'); },
        w32
      );
      const env = {
        memory: mem,
        WafexMemoryLoad: () => { calls.push('LD'); dv.setUint8(Number(FRAME) + OFF_FAULT, 1); return 0n; },
        WafexMemoryStore: () => { calls.push('ST'); return 0; },
        WafexMemoryAtomic: () => { calls.push('AT'); dv.setUint8(Number(FRAME) + OFF_FAULT, 1); return 0n; },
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
      const host0 = dv.getBigUint64(HOST_DATA, true);
      let leaked = fault === 0;
      let reason = fault === 0 ? 'NO_FAULT' : 'OK';
      if (target === 'rdx' && rdx === forbiddenVal) { leaked = true; reason = `RDX_LEAK=0x${rdx.toString(16)}`; }
      if (target === 'xmm2' && xmm2 === forbiddenVal) { leaked = true; reason = `XMM2_LEAK=0x${xmm2.toString(16)}`; }
      if (target === 'rmw' && host0 !== XMM0_SENTINEL) { leaked = true; reason = `RMW_MUTATED_HOST0=0x${host0.toString(16)}`; }
      if (leaked) report.check1_leaked++;
      else report.check1_passed++;
      report.check1_cases.push({ arch, name, ok: !leaked, fault, reason, calls });
    }

    // Check 2: WebAssembly.validate() matrix across inlineTlb={false,true}
    for (const inlineTlb of [false, true]) {
      for (const [name, hex] of CHECK2_CASES) {
        const bytes = Buffer.from(hex, 'hex');
        const res = sc.compile(0x401000n, bytes, 64, pages, { hoistFastMem: true, multiblock: true, inlineTlb });
        const raw = w32 ? patchMem32ImportShared(res.block) : res.block;
        report.check2_total++;
        if (WebAssembly.validate(raw)) {
          report.check2_valid++;
        } else {
          let msg = 'invalid';
          try { await WebAssembly.compile(raw); } catch (e) { msg = e.message; }
          report.check2_invalid.push({ arch, inlineTlb, name, error: msg });
        }
      }
    }

    // Check 2b: Strict non-polymorphic spare `local.tee` detector for MemoryOps.cpp:1568.
    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'z2-w374-c2b-'));
    try {
      for (const [name, hex] of CHECK2B_CASES) {
        const bytes = Buffer.from(hex, 'hex');
        const res = sc.compile(0x401000n, bytes, 64, pages, { hoistFastMem: true, multiblock: true, inlineTlb: false });
        const raw = w32 ? patchMem32ImportShared(res.block) : res.block;
        report.check2_total++;
        const wp = path.join(tmpDir, `${arch}_${name}.wasm`);
        fs.writeFileSync(wp, raw);
        const dis = execFileSync('wasm-objdump', ['-d', wp], { encoding: 'utf8' });
        if (!WebAssembly.validate(raw) || SPARE_LOCAL_TEE_RE.test(dis)) {
          report.check2_invalid.push({ arch, inlineTlb: false, name, error: 'SPARE_LOCAL_TEE_AT_MEMORYOPS_1568' });
        } else {
          report.check2_valid++;
        }
      }
    } finally {
      fs.rmSync(tmpDir, { recursive: true, force: true });
    }

    // Check 3: High-address (>4 GiB) MOVNTDQ + 32-bit OP_ADD/OP_COPY runtime proof (w64 & w32).
    const HIGH_VA = 0x100600000n;
    const LOW_VA = 0x00600000n;
    const STACK_VA = 0x00800000n;
    const HIGH_HOST = HOST_DATA;
    const LOW_HOST = HOST_DATA + 0x1000;
    const STACK_HOST = HOST_DATA + 0x2000;
    const RET_RIP = 0x402000n;
    const HIGH_SENT = 0xDEADBEEFCAFEC0DEn;
    const LOW_SENT = 0x1122334455667788n;
    const PAT0_LO = 0x0011223344556677n;
    const PAT0_HI = 0x8899AABBCCDDEEFFn;
    const PAT1_LO = 0xA1A2A3A4A5A6A7A8n;
    const PAT1_HI = 0xB1B2B3B4B5B6B7B8n;
    if (new Set([hashSlot(HIGH_VA), hashSlot(LOW_VA), hashSlot(STACK_VA)]).size !== 3) {
      throw new Error('Check 3 HIGH_VA, LOW_VA, and STACK_VA collided in page cache');
    }
    for (const [name, hex, lowOff] of CHECK3_CASES) {
      const bytes = Buffer.from(hex, 'hex');
      const res = sc.compile(0x401000n, bytes, 64, pages, { hoistFastMem: true, multiblock: true, inlineTlb: true });
      const raw = w32 ? patchMem32ImportShared(res.block) : res.block;
      report.check3_total++;
      if (!WebAssembly.validate(raw)) {
        report.check3_failed.push({ arch, name, error: 'INVALID_WASM' });
        continue;
      }
      const bm = await WebAssembly.compile(raw);
      const mem = w32
        ? new WebAssembly.Memory({ initial: 65536, maximum: 65536, shared: true })
        : new WebAssembly.Memory({ initial: 128n, maximum: 128n, address: 'i64' });
      const dv = new DataView(mem.buffer);
      setPageEntry(dv, HIGH_VA, HIGH_HOST, 3, EPOCH);
      setPageEntry(dv, LOW_VA, LOW_HOST, 3, EPOCH);
      setPageEntry(dv, STACK_VA, STACK_HOST, 3, EPOCH);
      for (let off = 0; off < 64; off += 8) {
        dv.setBigUint64(HIGH_HOST + off, HIGH_SENT, true);
        dv.setBigUint64(LOW_HOST + off, LOW_SENT, true);
      }
      dv.setBigUint64(STACK_HOST, RET_RIP, true);
      dv.setBigUint64(Number(FRAME) + OFF_RIP, 0x401000n, true);
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 4 * 8, STACK_VA, true); // rsp for trailing ret
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 7 * 8, HIGH_VA, true);  // rdi
      dv.setBigUint64(Number(FRAME) + OFF_GPR + 1 * 8, 1n, true);       // rcx
      dv.setBigUint64(Number(FRAME) + OFF_XMM + 0, PAT0_LO, true);
      dv.setBigUint64(Number(FRAME) + OFF_XMM + 8, PAT0_HI, true);
      dv.setBigUint64(Number(FRAME) + OFF_XMM + 16, PAT1_LO, true);
      dv.setBigUint64(Number(FRAME) + OFF_XMM + 24, PAT1_HI, true);
      dv.setBigUint64(Number(FRAME) + OFF_PCACHE, BigInt(PAGE_CACHE_BASE), true);
      dv.setBigUint64(Number(FRAME) + OFF_EPOCH, (EPOCH << 32n) | 1n, true);
      dv.setUint32(Number(FRAME) + OFF_BUDGET, 50000, true);

      const bridge = buildVecBridge(
        mem,
        () => { dv.setUint8(Number(FRAME) + OFF_FAULT, 1); return null; },
        (addr, data) => {
          const u = new Uint8Array(mem.buffer);
          let dst = -1;
          if (addr >= HIGH_VA && addr + BigInt(data.length) <= HIGH_VA + 0x1000n) {
            dst = HIGH_HOST + Number(addr - HIGH_VA);
          } else if (addr >= LOW_VA && addr + BigInt(data.length) <= LOW_VA + 0x1000n) {
            dst = LOW_HOST + Number(addr - LOW_VA);
          } else {
            dv.setUint8(Number(FRAME) + OFF_FAULT, 1);
            return;
          }
          u.set(data, dst);
        },
        w32
      );
      const env = {
        memory: mem,
        WafexMemoryLoad: () => { dv.setUint8(Number(FRAME) + OFF_FAULT, 1); return 0n; },
        WafexMemoryStore: () => 0,
        WafexMemoryAtomic: () => { dv.setUint8(Number(FRAME) + OFF_FAULT, 1); return 0n; },
        WafexMemoryLoadVector: bridge.load_vec,
        WafexMemoryStoreVector: bridge.store_vec,
        WafexFastMemProbeReadSpan: () => 0n,
        WafexFastMemProbeWriteSpan: () => 0n,
      };
      const impObj = {};
      for (const imp of WebAssembly.Module.imports(bm)) {
        impObj[imp.module] ??= {};
        impObj[imp.module][imp.name] = env[imp.name] ?? (() => 0);
      }
      const inst = await WebAssembly.instantiate(bm, impObj);
      inst.exports.run(FRAME);
      const fault = dv.getUint8(Number(FRAME) + OFF_FAULT);
      const rip = dv.getBigUint64(Number(FRAME) + OFF_RIP, true);
      const h0l = dv.getBigUint64(HIGH_HOST + 0, true);
      const h0h = dv.getBigUint64(HIGH_HOST + 8, true);
      const hGapL = dv.getBigUint64(HIGH_HOST + lowOff, true);
      const hGapH = dv.getBigUint64(HIGH_HOST + lowOff + 8, true);
      const lDstL = dv.getBigUint64(LOW_HOST + lowOff, true);
      const lDstH = dv.getBigUint64(LOW_HOST + lowOff + 8, true);
      if (fault !== 0 || rip !== RET_RIP || h0l !== PAT0_LO || h0h !== PAT0_HI ||
          hGapL !== HIGH_SENT || hGapH !== HIGH_SENT ||
          lDstL !== PAT1_LO || lDstH !== PAT1_HI) {
        report.check3_failed.push({
          arch,
          name,
          error: `fault=${fault} rip=${rip.toString(16)} h0=${h0l.toString(16)}:${h0h.toString(16)} hGap=${hGapL.toString(16)}:${hGapH.toString(16)} lDst=${lDstL.toString(16)}:${lDstH.toString(16)}`,
        });
      } else {
        report.check3_passed++;
      }
    }

    // Check 4: Cross-page RW->RO single-instruction vector/pair stores (zero torn bytes on P0).
    const C4_P1 = P0 + 0x1000n;
    const C4_HOST_P0 = HOST_DATA;
    const C4_HOST_P1 = HOST_DATA + 0x1000;
    const C4_HOST_STACK = HOST_DATA + 0x2000;
    const C4_SENT = 0x1122334455667788n;
    if (new Set([hashSlot(P0), hashSlot(C4_P1), hashSlot(STACK_VA)]).size !== 3) {
      throw new Error('Check 4 P0, P1, and STACK_VA collided in page cache');
    }
    for (const inlineTlb of [false, true]) {
      for (const [name, hex, pageOff] of CHECK4_CASES) {
        const bytes = Buffer.from(hex, 'hex');
        const res = sc.compile(0x401000n, bytes, 64, pages, { hoistFastMem: true, multiblock: true, inlineTlb });
        const raw = w32 ? patchMem32ImportShared(res.block) : res.block;
        report.check4_total++;
        if (!WebAssembly.validate(raw)) {
          report.check4_failed.push({ arch, inlineTlb, name, error: 'INVALID_WASM' });
          continue;
        }
        const bm = await WebAssembly.compile(raw);
        const mem = w32
          ? new WebAssembly.Memory({ initial: 65536, maximum: 65536, shared: true })
          : new WebAssembly.Memory({ initial: 128n, maximum: 128n, address: 'i64' });
        const dv = new DataView(mem.buffer);
        setPageEntry(dv, P0, C4_HOST_P0, 3, EPOCH);
        setPageEntry(dv, C4_P1, C4_HOST_P1, 1, EPOCH);
        setPageEntry(dv, STACK_VA, C4_HOST_STACK, 3, EPOCH);
        for (let off = 0xfe0; off < 0x1020; off += 8) {
          dv.setBigUint64(C4_HOST_P0 + off, C4_SENT, true);
        }
        dv.setBigUint64(C4_HOST_STACK, RET_RIP, true);
        dv.setBigUint64(Number(FRAME) + OFF_RIP, 0x401000n, true);
        dv.setBigUint64(Number(FRAME) + OFF_GPR + 4 * 8, STACK_VA, true);
        dv.setBigUint64(Number(FRAME) + OFF_GPR + 7 * 8, P0 + pageOff, true);
        dv.setBigUint64(Number(FRAME) + OFF_XMM + 0, PAT0_LO, true);
        dv.setBigUint64(Number(FRAME) + OFF_XMM + 8, PAT0_HI, true);
        dv.setBigUint64(Number(FRAME) + OFF_XMM + 16, PAT1_LO, true);
        dv.setBigUint64(Number(FRAME) + OFF_XMM + 24, PAT1_HI, true);
        dv.setBigUint64(Number(FRAME) + OFF_PCACHE, BigInt(PAGE_CACHE_BASE), true);
        dv.setBigUint64(Number(FRAME) + OFF_EPOCH, (EPOCH << 32n) | 1n, true);
        dv.setUint32(Number(FRAME) + OFF_BUDGET, 50000, true);

        const spanWritable = (addr, len) => {
          const start = BigInt(addr);
          const n = BigInt(len);
          if (n <= 0n) return true;
          let cur = start;
          const end = start + n;
          while (cur < end) {
            const page = cur & ~0xfffn;
            if (page !== P0) {
              dv.setUint8(Number(FRAME) + OFF_FAULT, 1);
              return false;
            }
            const nextPage = page + 0x1000n;
            cur = nextPage < end ? nextPage : end;
          }
          return true;
        };
        const bridge = buildVecBridge(
          mem,
          () => { dv.setUint8(Number(FRAME) + OFF_FAULT, 1); return null; },
          (addr, data) => {
            if (!spanWritable(addr, data.length)) return;
            const u = new Uint8Array(mem.buffer);
            u.set(data, C4_HOST_P0 + Number(BigInt(addr) - P0));
          },
          w32
        );
        const env = {
          memory: mem,
          WafexMemoryLoad: () => { dv.setUint8(Number(FRAME) + OFF_FAULT, 1); return 0n; },
          WafexMemoryStore: (addr, val, _f, width) => {
            const w = Number(width);
            if (w > 8 && w <= 1024) {
              spanWritable(addr, w);
              return;
            }
            if (!spanWritable(addr, w)) return;
            const off = C4_HOST_P0 + Number(BigInt(addr) - P0);
            const v = BigInt.asUintN(64, BigInt(val));
            for (let i = 0; i < w; i++) {
              dv.setUint8(off + i, Number((v >> BigInt(i * 8)) & 0xffn));
            }
          },
          WafexMemoryAtomic: () => { dv.setUint8(Number(FRAME) + OFF_FAULT, 1); return 0n; },
          WafexMemoryLoadVector: bridge.load_vec,
          WafexMemoryStoreVector: bridge.store_vec,
          WafexFastMemProbeReadSpan: () => 0n,
          WafexFastMemProbeWriteSpan: () => 0n,
        };
        const impObj = {};
        for (const imp of WebAssembly.Module.imports(bm)) {
          impObj[imp.module] ??= {};
          impObj[imp.module][imp.name] = env[imp.name] ?? (() => 0);
        }
        const inst = await WebAssembly.instantiate(bm, impObj);
        inst.exports.run(FRAME);
        const fault = dv.getUint8(Number(FRAME) + OFF_FAULT);
        let torn = false;
        for (let off = 0xfe0; off < 0x1020; off += 8) {
          if (dv.getBigUint64(C4_HOST_P0 + off, true) !== C4_SENT) {
            torn = true;
            break;
          }
        }
        if (fault === 0 || torn) {
          report.check4_failed.push({ arch, inlineTlb, name, error: `fault=${fault} torn=${torn}` });
        } else {
          report.check4_passed++;
        }
      }
    }
  }

  if (OUT_JSON) {
    fs.mkdirSync(path.dirname(OUT_JSON), { recursive: true });
    fs.writeFileSync(OUT_JSON, JSON.stringify(report, null, 2) + '\n');
  }

  const ok = report.check1_leaked === 0 && report.check2_invalid.length === 0 && report.check3_failed.length === 0 && report.check4_failed.length === 0;
  if (ok) {
    console.log(`Z2_W374_GATE_OK sha256=${compSha.slice(0, 16)}... check1=${report.check1_passed}/${report.check1_total} leaked=0 check2=${report.check2_valid}/${report.check2_total} invalid=0 check3=${report.check3_passed}/${report.check3_total} failed=0 check4=${report.check4_passed}/${report.check4_total} failed=0`);
    process.exit(0);
  } else {
    console.error(`Z2_W374_GATE_FAIL sha256=${compSha.slice(0, 16)}... check1=${report.check1_passed}/${report.check1_total} leaked=${report.check1_leaked} check2=${report.check2_valid}/${report.check2_total} invalid=${report.check2_invalid.length} check3=${report.check3_passed}/${report.check3_total} failed=${report.check3_failed.length} check4=${report.check4_passed}/${report.check4_total} failed=${report.check4_failed.length}`);
    for (const c of report.check1_cases) if (!c.ok) console.error(`  CHECK1_LEAK ${c.arch} ${c.name}: ${c.reason}`);
    for (const e of report.check2_invalid) console.error(`  CHECK2_INVALID ${e.arch} inlineTlb=${e.inlineTlb} ${e.name}: ${e.error}`);
    for (const e of report.check3_failed) console.error(`  CHECK3_FAIL ${e.arch} ${e.name}: ${e.error}`);
    for (const e of report.check4_failed) console.error(`  CHECK4_FAIL ${e.arch} inlineTlb=${e.inlineTlb} ${e.name}: ${e.error}`);
    process.exit(1);
  }
}

main().catch((err) => {
  console.error('Z2_W374_GATE_ERROR:', err);
  process.exit(2);
});
