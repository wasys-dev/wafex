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
import { createFastMemHelpers, canonicalImportName } from '../runtime/fastmem-helpers-wasm.mjs';



const FRAME = 0x40000n;
const OFF_PARITY = 16;
const OFF_AUX = 20;
const OFF_RIP = 24;
const OFF_GPR = 32;
const OFF_XMM = 448;
const OFF_FLAGS = 1008;
const OFF_FAULT = 1808;
const OFF_FAULT_SIGNAL = 1809;
const OFF_FAULT_TRAPNO = 1810;
const OFF_FAULT_CODE = 1811;
const OFF_FAULT_ERROR = 1812;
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
const HOST_STACK = Number(FRAME) + 0x4000;
const HOST_RIPREL = Number(FRAME) + 0x5000;
const STACK_VA = 0x00800000n;
const RIPREL_VA = 0x00402000n;
const RET_RIP = 0x403000n;
const EPOCH = 1n;
const SIGSEGV = 11;
const X86_TRAPNO_GP = 13;
const SI_KERNEL = 128;
const RFLAGS_ARITH_MASK = 0x8d5;
const XMM0_HI_SENTINEL = 0x0123456789ABCDEFn;
const VEC_PAT_LO = 0x0011223344556677n;
const VEC_PAT_HI = 0x8899AABBCCDDEEFFn;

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

// Z3 W346 (wafex#56): Real snapshot-compiler execution tests for misaligned
// MOVNTDQA/MOVDQA/MOVAPS #GP(0) alignment-fault exits after flag-producing SUB.
// Verifies exact faulting RIP, SIGSEGV/X86_TRAPNO_GP/SI_KERNEL/err=0 metadata,
// all 6 arithmetic flags (CF/PF/AF/ZF/SF/OF) vs opposite initial state,
// preserved destination XMM0, and zero memory loads, paired with aligned controls.
function popcount8(x) {
  let v = x & 0xff;
  v -= (v >>> 1) & 0x55;
  v = (v & 0x33) + ((v >>> 2) & 0x33);
  return ((v + (v >>> 4)) & 0x0f);
}

// Mirrors SnapshotDispatch.c:145-163 (DF=0, arith bits from f).
function writeRflags(dv, frameBase, f) {
  dv.setBigUint64(frameBase + OFF_FLAGS, 0n, true);
  dv.setBigUint64(frameBase + OFF_FLAGS + 8, 1n << 16n, true); // DF byte 10 = 1 (DF=0)
  dv.setBigUint64(frameBase + OFF_FLAGS + 16, 0n, true);
  dv.setUint32(frameBase + OFF_PARITY, (f & 4) ? 0 : 1, true);
  dv.setUint32(frameBase + OFF_AUX, f & 16, true);
  const nzcv = (((f & 128) << 24) | ((f & 64) << 24) |
                (((f ^ 1) & 1) << 29) | ((f & 2048) << 17)) >>> 0;
  dv.setUint32(frameBase + OFF_FLAGS + 24, nzcv, true);
}

// Mirrors SnapshotDispatch.c:165-170 (returns CF|PF|AF|ZF|SF|OF mask 0x8d5).
function readRflags(dv, frameBase) {
  const nzcv = dv.getUint32(frameBase + OFF_FLAGS + 24, true);
  const pf = dv.getUint32(frameBase + OFF_PARITY, true) & 0xff;
  const afRaw = dv.getUint32(frameBase + OFF_AUX, true);
  const pBit = (popcount8(pf ^ 1) & 1) ? 4 : 0;
  return (((nzcv >>> 24) & 0xc0) | (((nzcv >>> 29) ^ 1) & 1) |
          ((nzcv >>> 17) & 0x800) | ((pf ^ afRaw) & 0x10) | pBit) & RFLAGS_ARITH_MASK;
}

const SEQ_SUB_JNE_MOVNTDQA = '4883e9017501c3660f382a07c3';          // 401000: sub rcx,1; jne +1; ret; 401007: movntdqa xmm0,[rdi]; ret
const SEQ_SUB_JE_MOVNTDQA  = '4883e9017401c3660f382a07c3';          // 401000: sub rcx,1; je  +1; ret; 401007: movntdqa xmm0,[rdi]; ret
const SEQ_SUB_MOVNTDQA     = '4829d8660f382a07c3';                  // 401000: sub rax,rbx; 401003: movntdqa xmm0,[rdi]; ret
const SEQ_SUB_MOVDQA       = '4829d8660f6f07c3';                    // 401000: sub rax,rbx; 401003: movdqa   xmm0,[rdi]; ret
const SEQ_SUB_MOVAPS       = '4829d80f2807c3';                      // 401000: sub rax,rbx; 401003: movaps   xmm0,[rdi]; ret
const SEQ_SUB_JNE_MOVDQA   = '4883e9017501c3660f6f07c3';            // 401000: sub rcx,1; jne +1; ret; 401007: movdqa   xmm0,[rdi]; ret
const SEQ_SUB_JNE_MOVAPS   = '4883e9017501c30f2807c3';              // 401000: sub rcx,1; jne +1; ret; 401007: movaps   xmm0,[rdi]; ret
const SEQ_SUB_JNE_NT_RIP_M = '4883e9017501c3660f382a05f80f0000c3';  // 401007: movntdqa xmm0,[rip+0xff8] (0x402008)
const SEQ_SUB_JNE_NT_RIP_A = '4883e9017501c3660f382a05f00f0000c3';  // 401007: movntdqa xmm0,[rip+0xff0] (0x402000)

const MOVNT_GP_CASES = [
  // Multi-block sub -> jne/je -> movntdqa (BlockColdEdgeFlagReplays + OP_VLOADNONTEMPORAL)
  { name: 'gp_sub_jne_movntdqa_underflow_mis', hex: SEQ_SUB_JNE_MOVNTDQA, fault: true,  faultRip: 0x401007n, addrOff: 8n,  rcx: 0n,                  expReg: 'rcx', expVal: 0xffffffffffffffffn, initFlags: 0x840, expFlags: 0x095 },
  { name: 'gp_sub_jne_movntdqa_underflow_aln', hex: SEQ_SUB_JNE_MOVNTDQA, fault: false, faultRip: 0n,        addrOff: 0n,  rcx: 0n,                  expReg: 'rcx', expVal: 0xffffffffffffffffn, initFlags: 0x840, expFlags: 0x095 },
  { name: 'gp_sub_jne_movntdqa_of_mis',        hex: SEQ_SUB_JNE_MOVNTDQA, fault: true,  faultRip: 0x401007n, addrOff: 1n,  rcx: 0x8000000000000000n, expReg: 'rcx', expVal: 0x7fffffffffffffffn, initFlags: 0x0c1, expFlags: 0x814 },
  { name: 'gp_sub_jne_movntdqa_of_aln',        hex: SEQ_SUB_JNE_MOVNTDQA, fault: false, faultRip: 0n,        addrOff: 0n,  rcx: 0x8000000000000000n, expReg: 'rcx', expVal: 0x7fffffffffffffffn, initFlags: 0x0c1, expFlags: 0x814 },
  { name: 'gp_sub_jne_movntdqa_pos_mis',       hex: SEQ_SUB_JNE_MOVNTDQA, fault: true,  faultRip: 0x401007n, addrOff: 15n, rcx: 2n,                  expReg: 'rcx', expVal: 1n,                  initFlags: 0x8d5, expFlags: 0x000 },
  { name: 'gp_sub_je_movntdqa_zero_mis',       hex: SEQ_SUB_JE_MOVNTDQA,  fault: true,  faultRip: 0x401007n, addrOff: 4n,  rcx: 1n,                  expReg: 'rcx', expVal: 0n,                  initFlags: 0x891, expFlags: 0x044 },
  { name: 'gp_sub_je_movntdqa_zero_aln',       hex: SEQ_SUB_JE_MOVNTDQA,  fault: false, faultRip: 0n,        addrOff: 0n,  rcx: 1n,                  expReg: 'rcx', expVal: 0n,                  initFlags: 0x891, expFlags: 0x044 },
  // Same-block sub rax, rbx -> movntdqa / movdqa / movaps
  { name: 'gp_sub_rax_rbx_movntdqa_mis',       hex: SEQ_SUB_MOVNTDQA,     fault: true,  faultRip: 0x401003n, addrOff: 8n,  rax: 5n, rbx: 10n,        expReg: 'rax', expVal: 0xfffffffffffffffbn, initFlags: 0x844, expFlags: 0x091 },
  { name: 'gp_sub_rax_rbx_movntdqa_aln',       hex: SEQ_SUB_MOVNTDQA,     fault: false, faultRip: 0n,        addrOff: 0n,  rax: 5n, rbx: 10n,        expReg: 'rax', expVal: 0xfffffffffffffffbn, initFlags: 0x844, expFlags: 0x091 },
  { name: 'gp_sub_rax_rbx_movntdqa_of_mis',    hex: SEQ_SUB_MOVNTDQA,     fault: true,  faultRip: 0x401003n, addrOff: 1n,  rax: 0x8000000000000000n, rbx: 5n, expReg: 'rax', expVal: 0x7ffffffffffffffbn, initFlags: 0x0c5, expFlags: 0x810 },
  { name: 'gp_sub_rax_rbx_movdqa_mis',         hex: SEQ_SUB_MOVDQA,       fault: true,  faultRip: 0x401003n, addrOff: 8n,  rax: 5n, rbx: 10n,        expReg: 'rax', expVal: 0xfffffffffffffffbn, initFlags: 0x844, expFlags: 0x091 },
  { name: 'gp_sub_rax_rbx_movdqa_aln',         hex: SEQ_SUB_MOVDQA,       fault: false, faultRip: 0n,        addrOff: 0n,  rax: 5n, rbx: 10n,        expReg: 'rax', expVal: 0xfffffffffffffffbn, initFlags: 0x844, expFlags: 0x091 },
  { name: 'gp_sub_rax_rbx_movaps_mis',         hex: SEQ_SUB_MOVAPS,       fault: true,  faultRip: 0x401003n, addrOff: 8n,  rax: 5n, rbx: 10n,        expReg: 'rax', expVal: 0xfffffffffffffffbn, initFlags: 0x844, expFlags: 0x091 },
  { name: 'gp_sub_rax_rbx_movaps_aln',         hex: SEQ_SUB_MOVAPS,       fault: false, faultRip: 0n,        addrOff: 0n,  rax: 5n, rbx: 10n,        expReg: 'rax', expVal: 0xfffffffffffffffbn, initFlags: 0x844, expFlags: 0x091 },
  // Multi-block sub -> jne -> movdqa / movaps (OP_WASMCHECKALIGNMENT cold-edge replay)
  { name: 'gp_sub_jne_movdqa_mis',             hex: SEQ_SUB_JNE_MOVDQA,   fault: true,  faultRip: 0x401007n, addrOff: 8n,  rcx: 0n,                  expReg: 'rcx', expVal: 0xffffffffffffffffn, initFlags: 0x840, expFlags: 0x095 },
  { name: 'gp_sub_jne_movaps_mis',             hex: SEQ_SUB_JNE_MOVAPS,   fault: true,  faultRip: 0x401007n, addrOff: 8n,  rcx: 0n,                  expReg: 'rcx', expVal: 0xffffffffffffffffn, initFlags: 0x840, expFlags: 0x095 },
  // Constant / RIP-relative misaligned vs aligned movntdqa after sub -> jne
  { name: 'gp_sub_jne_movntdqa_rip_mis',       hex: SEQ_SUB_JNE_NT_RIP_M, fault: true,  faultRip: 0x401007n, ripRel: true, rcx: 0n,                 expReg: 'rcx', expVal: 0xffffffffffffffffn, initFlags: 0x840, expFlags: 0x095 },
  { name: 'gp_sub_jne_movntdqa_rip_aln',       hex: SEQ_SUB_JNE_NT_RIP_A, fault: false, faultRip: 0n,        ripRel: true, rcx: 0n,                 expReg: 'rcx', expVal: 0xffffffffffffffffn, initFlags: 0x840, expFlags: 0x095 },
];

async function runMovntGpFlagReplayChecks(arch, w32, sc, pages, P1, P2, report) {
  if (new Set([hashSlot(P1), hashSlot(P2), hashSlot(STACK_VA), hashSlot(RIPREL_VA)]).size !== 4) {
    throw new Error(`MOVNT #GP check page cache collision on ${arch}`);
  }
  const seenHex = new Set();
  for (const c of MOVNT_GP_CASES) {
    if (!seenHex.has(c.hex)) {
      seenHex.add(c.hex);
      const r0 = sc.compile(0x401000n, Buffer.from(c.hex, 'hex'), 64, pages, { hoistFastMem: true, multiblock: true, inlineTlb: false });
      const raw0 = w32 ? patchMem32ImportShared(r0.block) : r0.block;
      report.total++;
      if (WebAssembly.validate(raw0)) report.passed++;
      else {
        report.failed++;
        report.invalid_wasm++;
        report.failures.push(`${arch}_itlb0_${c.name}: INVALID_WASM`);
      }
    }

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
    const frameBase = Number(FRAME);
    setPageEntry(dv, P1, HOST_P1, 3, EPOCH);
    setPageEntry(dv, STACK_VA, HOST_STACK, 3, EPOCH);
    setPageEntry(dv, RIPREL_VA, HOST_RIPREL, 3, EPOCH);
    dv.setBigUint64(HOST_P1, VEC_PAT_LO, true);
    dv.setBigUint64(HOST_P1 + 8, VEC_PAT_HI, true);
    dv.setBigUint64(HOST_RIPREL, VEC_PAT_LO, true);
    dv.setBigUint64(HOST_RIPREL + 8, VEC_PAT_HI, true);
    dv.setBigUint64(HOST_STACK, RET_RIP, true);

    const targetVa = c.ripRel ? (c.fault ? RIPREL_VA + 8n : RIPREL_VA) : (P1 + c.addrOff);
    dv.setBigUint64(frameBase + OFF_RIP, 0x401000n, true);
    dv.setBigUint64(frameBase + OFF_GPR + 0 * 8, c.rax ?? RAX_SENTINEL, true);
    dv.setBigUint64(frameBase + OFF_GPR + 1 * 8, c.rcx ?? 1n, true);
    dv.setBigUint64(frameBase + OFF_GPR + 3 * 8, c.rbx ?? RBX_SENTINEL, true);
    dv.setBigUint64(frameBase + OFF_GPR + 4 * 8, STACK_VA, true);
    dv.setBigUint64(frameBase + OFF_GPR + 7 * 8, c.ripRel ? 0n : targetVa, true);
    dv.setBigUint64(frameBase + OFF_XMM + 0, XMM0_SENTINEL, true);
    dv.setBigUint64(frameBase + OFF_XMM + 8, XMM0_HI_SENTINEL, true);
    writeRflags(dv, frameBase, c.initFlags);
    dv.setBigUint64(frameBase + OFF_PCACHE, BigInt(PAGE_CACHE_BASE), true);
    dv.setBigUint64(frameBase + OFF_EPOCH, (EPOCH << 32n) | 1n, true);
    dv.setUint32(frameBase + OFF_BUDGET, 50000, true);

    const calls = [];
    const bridge = buildVecBridge(
      mem,
      (addr) => {
        calls.push(`VLD(0x${addr.toString(16)})`);
        if (!c.fault && addr === targetVa) {
          const out = new Uint8Array(16);
          const d2 = new DataView(out.buffer);
          d2.setBigUint64(0, VEC_PAT_LO, true);
          d2.setBigUint64(8, VEC_PAT_HI, true);
          return out;
        }
        dv.setUint8(frameBase + OFF_FAULT, 1);
        return null;
      },
      (addr) => { calls.push(`VST(0x${addr.toString(16)})`); },
      w32
    );
    const baseEnv = {
      memory: mem,
      WafexMemoryLoad: (addr) => { calls.push(`LD(0x${addr.toString(16)})`); dv.setUint8(frameBase + OFF_FAULT, 1); return 0n; },
      WafexMemoryStore: (addr) => { calls.push(`ST(0x${addr.toString(16)})`); dv.setUint8(frameBase + OFF_FAULT, 1); return 0; },
      WafexMemoryAtomic: (addr) => { calls.push(`AT(0x${addr.toString(16)})`); dv.setUint8(frameBase + OFF_FAULT, 1); return 0n; },
      WafexMemoryLoadVector: bridge.load_vec,
      WafexMemoryStoreVector: bridge.store_vec,
      WafexFastMemProbeReadSpan: () => { calls.push('PR_R'); return 0n; },
      WafexFastMemProbeWriteSpan: () => { calls.push('PR_W'); return 0n; },
    };
    const helpers = createFastMemHelpers({
      memory: mem,
      mem32Table32: w32,
      sharedMemory: w32,
      minPages: w32 ? 65536 : 128,
      maxPages: w32 ? 65536 : 128,
      fallbackImports: baseEnv,
    });
    const env = { ...helpers, ...baseEnv };
    const impObj = {};
    for (const imp of WebAssembly.Module.imports(bm)) {
      impObj[imp.module] ??= {};
      impObj[imp.module][imp.name] = env[canonicalImportName(imp.name)] ?? env[imp.name] ?? (() => 0);
    }
    const inst = await WebAssembly.instantiate(bm, impObj);
    inst.exports.run(FRAME);

    const fault = dv.getUint8(frameBase + OFF_FAULT);
    const signal = dv.getUint8(frameBase + OFF_FAULT_SIGNAL);
    const trap = dv.getUint8(frameBase + OFF_FAULT_TRAPNO);
    const code = dv.getUint8(frameBase + OFF_FAULT_CODE);
    const err = dv.getUint16(frameBase + OFF_FAULT_ERROR, true);
    const rip = dv.getBigUint64(frameBase + OFF_RIP, true);
    const rflags = readRflags(dv, frameBase);
    const regIdx = c.expReg === 'rcx' ? 1 : 0;
    const regGot = dv.getBigUint64(frameBase + OFF_GPR + regIdx * 8, true);
    const xmm0Lo = dv.getBigUint64(frameBase + OFF_XMM + 0, true);
    const xmm0Hi = dv.getBigUint64(frameBase + OFF_XMM + 8, true);

    const errs = [];
    if (c.fault) {
      if (fault !== 1 || signal !== SIGSEGV || trap !== X86_TRAPNO_GP || code !== SI_KERNEL || err !== 0) {
        errs.push(`faultMeta(${fault},${signal},${trap},${code},${err})`);
      }
      if (rip !== c.faultRip) errs.push(`rip=0x${rip.toString(16)}!=0x${c.faultRip.toString(16)}`);
      if (xmm0Lo !== XMM0_SENTINEL || xmm0Hi !== XMM0_HI_SENTINEL) errs.push('xmm0_mutated_on_gp');
      if (calls.length !== 0) errs.push(`unexpected_calls(${calls.join(',')})`);
    } else {
      if (fault !== 0) errs.push(`unexpected_fault(${fault},${signal},${trap})`);
      if (rip !== RET_RIP) errs.push(`rip=0x${rip.toString(16)}!=0x${RET_RIP.toString(16)}`);
      if (xmm0Lo !== VEC_PAT_LO || xmm0Hi !== VEC_PAT_HI) errs.push(`xmm0_mismatch(0x${xmm0Lo.toString(16)}:0x${xmm0Hi.toString(16)})`);
      if (calls.some((k) => !k.startsWith('VLD('))) errs.push(`unexpected_calls(${calls.join(',')})`);
    }
    if (rflags !== c.expFlags) errs.push(`rflags=0x${rflags.toString(16)}!=0x${c.expFlags.toString(16)}`);
    if (regGot !== c.expVal) errs.push(`${c.expReg}=0x${regGot.toString(16)}!=0x${c.expVal.toString(16)}`);

    const ok = errs.length === 0;
    const reason = ok ? 'OK' : errs.join('; ');
    if (ok) report.passed++;
    else {
      report.failed++;
      report.failures.push(`${arch}_itlb1_${c.name}: ${reason}`);
    }
    report.cases.push({ arch, name: c.name, mode: c.fault ? 'gp_align_fault' : 'aligned_control', ok, fault, signal, trap, rip: `0x${rip.toString(16)}`, rflags: `0x${rflags.toString(16)}`, reason, calls });
  }
}


// Z2 W602: Exact musl printf_core (0x402cb4..0x402d10, mi=15) dual-stream span
// probe regression (Stream0 pure-store to RSP incl. %fs:0x28 stack canary +
// Stream1 L0-miss inline hash-TLB read from R13 with loop backedge).
// On unfixed wasm64 (9de55c57), Stream1 reused WasmMemFastPtrLocal as EntryLocal,
// clobbering Stream0's HostPtr and writing the canary directly into
// WasmMemoryPageCache::Entries[] (offset +156 from entryPtr) while leaving
// [RSP+0xb8] zero.
async function runZ2W602DualStreamTlbAliasCheck(arch, w32, sc, pages, report) {
  const SEQ_PRINTF_CORE =
    '488954242048894c243064488b04252800000048898424b8000000' +
    '31c0c744241c00000000410fb645004501c484c00f844f050000' +
    '4d89ebeb0f6690410fb643014983c30184c074733c2575ef4c89db' +
    'eb17662e0f1f8400000000004883c302';
  const OFF_FSBASE = 1000;
  const FS_VA = 0x00802000n;
  const R13_VA = 0x00406000n;
  const NBR_VA = 0x00407000n; // hashSlot(R13_VA) + 1: adjacent entry hit by +156 store
  const HOST_FS = Number(FRAME) + 0x5000;
  const HOST_R13 = Number(FRAME) + 0x6000;
  const HOST_NBR = Number(FRAME) + 0x7000;
  const CANARY = 0x203b2c0e90360072n;
  const RDX_VAL = 0x123456789abcdef0n;
  const RCX_VAL = 0x0fedcba987654321n;

  for (const inlineTlb of [false, true]) {
    const name = `z2_w602_dual_stream_tlb_alias_itlb${inlineTlb ? 1 : 0}`;
    const res = sc.compile(0x402cb4n, Buffer.from(SEQ_PRINTF_CORE, 'hex'), 15, pages, {
      hoistFastMem: true,
      multiblock: true,
      inlineTlb,
    });
    const raw = w32 ? patchMem32ImportShared(res.block) : res.block;
    report.total++;
    if (!WebAssembly.validate(raw)) {
      report.failed++;
      report.invalid_wasm++;
      report.failures.push(`${arch}_${name}: INVALID_WASM`);
      continue;
    }
    const bm = await WebAssembly.compile(raw);
    const mem = w32
      ? new WebAssembly.Memory({ initial: 65536, maximum: 65536, shared: true })
      : new WebAssembly.Memory({ initial: 128n, maximum: 128n, address: 'i64' });
    const dv = new DataView(mem.buffer);
    const frameBase = Number(FRAME);

    // Seed PageCache: stack (RW), FS base (RO), R13 (RO), adjacent neighbor (RO).
    setPageEntry(dv, STACK_VA, HOST_STACK, 3, EPOCH);
    setPageEntry(dv, FS_VA, HOST_FS, 1, EPOCH);
    setPageEntry(dv, R13_VA, HOST_R13, 1, EPOCH);
    setPageEntry(dv, NBR_VA, HOST_NBR, 1, EPOCH);
    dv.setBigUint64(HOST_FS + 0x28, CANARY, true);
    // NUL-terminated single-char format string (exits cleanly via je @0x402cfd+7).
    dv.setUint8(HOST_R13 + 0, 0x41);
    dv.setUint8(HOST_R13 + 1, 0x00);
    dv.setBigUint64(HOST_STACK + 0x1c, 0xdeadbeefdeadbeefn, true);
    dv.setBigUint64(HOST_STACK + 0x20, 0n, true);
    dv.setBigUint64(HOST_STACK + 0x30, 0n, true);
    dv.setBigUint64(HOST_STACK + 0xb8, 0n, true);

    // Snapshot all 16384 PageCache entries before execution.
    const cacheOff = PAGE_CACHE_BASE + 128;
    const cacheBytes = 16384 * 32;
    const beforeCache = new Uint8Array(mem.buffer.slice(cacheOff, cacheOff + cacheBytes));

    dv.setBigUint64(frameBase + OFF_RIP, 0x402cb4n, true);
    dv.setBigUint64(frameBase + OFF_GPR + 0 * 8, 0n, true);       // rax
    dv.setBigUint64(frameBase + OFF_GPR + 1 * 8, RCX_VAL, true);  // rcx
    dv.setBigUint64(frameBase + OFF_GPR + 2 * 8, RDX_VAL, true);  // rdx
    dv.setBigUint64(frameBase + OFF_GPR + 4 * 8, STACK_VA, true); // rsp
    dv.setBigUint64(frameBase + OFF_GPR + 13 * 8, R13_VA, true);  // r13
    dv.setBigUint64(frameBase + OFF_FSBASE, FS_VA, true);         // fs_base
    dv.setBigUint64(frameBase + OFF_PCACHE, BigInt(PAGE_CACHE_BASE), true);
    dv.setBigUint64(frameBase + OFF_EPOCH, (EPOCH << 32n) | 1n, true);
    dv.setUint32(frameBase + OFF_BUDGET, 50000, true);

    const calls = [];
    const vecBridge = buildVecBridge(mem, () => null, () => {}, w32);
    const baseEnv = {
      memory: mem,
      WafexMemoryLoad: (addr) => { calls.push(`LD(0x${addr.toString(16)})`); return 0n; },
      WafexMemoryStore: (addr, val) => { calls.push(`ST(0x${addr.toString(16)}=0x${val.toString(16)})`); },
      WafexMemoryAtomic: () => 0n,
      WafexMemoryLoadVector: vecBridge.load_vec,
      WafexMemoryStoreVector: vecBridge.store_vec,
      WafexFastMemProbeReadSpan: () => { calls.push('PR_R'); return 0n; },
      WafexFastMemProbeWriteSpan: () => { calls.push('PR_W'); return 0n; },
    };
    const helpers = createFastMemHelpers({
      memory: mem,
      mem32Table32: w32,
      sharedMemory: w32,
      minPages: w32 ? 65536 : 128,
      maxPages: w32 ? 65536 : 128,
      fallbackImports: baseEnv,
    });
    const env = { ...helpers, ...baseEnv };
    const impObj = {};
    for (const imp of WebAssembly.Module.imports(bm)) {
      impObj[imp.module] ??= {};
      impObj[imp.module][imp.name] = env[canonicalImportName(imp.name)] ?? env[imp.name] ?? (() => 0);
    }
    const inst = await WebAssembly.instantiate(bm, impObj);
    inst.exports.run(FRAME);

    const errs = [];
    const fault = dv.getUint8(frameBase + OFF_FAULT);
    const gotCanary = dv.getBigUint64(HOST_STACK + 0xb8, true);
    const gotRdx = dv.getBigUint64(HOST_STACK + 0x20, true);
    const gotRcx = dv.getBigUint64(HOST_STACK + 0x30, true);
    const gotZ = dv.getUint32(HOST_STACK + 0x1c, true);
    if (fault !== 0) errs.push(`unexpected_fault=${fault}`);
    if (gotCanary !== CANARY) errs.push(`canary=0x${gotCanary.toString(16)}!=0x${CANARY.toString(16)}`);
    if (gotRdx !== RDX_VAL) errs.push(`rdx_store=0x${gotRdx.toString(16)}`);
    if (gotRcx !== RCX_VAL) errs.push(`rcx_store=0x${gotRcx.toString(16)}`);
    if (gotZ !== 0) errs.push(`zero_store=0x${gotZ.toString(16)}`);

    const afterCache = new Uint8Array(mem.buffer, cacheOff, cacheBytes);
    for (let i = 0; i < cacheBytes; i++) {
      if (beforeCache[i] !== afterCache[i]) {
        errs.push(`page_cache_corrupted@+0x${(128 + i).toString(16)}(0x${beforeCache[i].toString(16)}->0x${afterCache[i].toString(16)})`);
        break;
      }
    }

    const ok = errs.length === 0;
    const reason = ok ? 'OK' : errs.join('; ');
    if (ok) report.passed++;
    else {
      report.failed++;
      report.failures.push(`${arch}_${name}: ${reason}`);
    }
    report.cases.push({ arch, name, mode: 'z2_w602_dual_stream_tlb_alias', ok, reason, calls });
  }
}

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
      const baseEnv = {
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
      const helpers = createFastMemHelpers({
        memory: mem,
        mem32Table32: w32,
        sharedMemory: w32,
        minPages: w32 ? 65536 : 128,
        maxPages: w32 ? 65536 : 128,
        fallbackImports: baseEnv,
      });
      const env = { ...helpers, ...baseEnv };
      const impObj = {};
      for (const imp of WebAssembly.Module.imports(bm)) {
        impObj[imp.module] ??= {};
        impObj[imp.module][imp.name] = env[canonicalImportName(imp.name)] ?? env[imp.name] ?? (() => 0);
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

    // 3) Misaligned MOVNTDQA/MOVDQA/MOVAPS #GP flag-replay & RIP checks vs aligned controls.
    await runMovntGpFlagReplayChecks(arch, w32, sc, pages, P1, P2, report);

    // 4) Z2 W602: Dual-stream Stream0 store + Stream1 L0-miss inline hash-TLB read refill.
    await runZ2W602DualStreamTlbAliasCheck(arch, w32, sc, pages, report);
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
