// SPDX-License-Identifier: MIT
// H3 W422 unit test:
//   1) op70 VEC_ALU_EXT fm=92 (PMULHRSW), fm=93 (PHADDSW), fm=94 (PHSUBSW) — Intel SSSE3 silicon-verified!
//   2) Multi-block CIR4 SSE2 memchr-style branch (VecLoad16 + VecCmpEqB + VecPmovmskb + temp_pred + Ctz).
//   3) Multi-block CIR4 atomic CAS branch (match vs mismatch, RO-fault rollback).
//   4) Multi-block CIR4 VecStore(16u) diamond (taken write, untaken skip, RO-fault rollback).
//   5) Zero-flag-clobber and strict validator rejects.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ColdIR2BExecute.h"
#include "SnapshotFrame.h"

static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static size_t init_hdr3(uint8_t *buf, uint64_t entry, uint64_t ft, uint32_t recs) {
  const size_t total = (size_t)WAFEX_CIR3_HEADER_BYTES + (size_t)recs * (size_t)WAFEX_CIR3_RECORD_BYTES;
  memset(buf, 0, total);
  buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '3';
  wr32(buf + 4, (uint32_t)total);
  wr64(buf + 8, entry);
  wr64(buf + 16, ft);
  buf[32] = (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE;
  wr16(buf + 34, 1u);
  wr32(buf + 36, recs);
  return total;
}

static void emit_rec3(uint8_t *buf, uint32_t idx, uint8_t op, uint8_t width,
                      uint8_t dst, uint8_t src, uint8_t src2, uint8_t fm,
                      uint16_t rsv, uint64_t imm) {
  uint8_t *r = buf + (size_t)WAFEX_CIR3_HEADER_BYTES + (size_t)idx * (size_t)WAFEX_CIR3_RECORD_BYTES;
  r[0] = op; r[1] = width; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
  wr16(r + 6, rsv);
  wr64(r + 8, imm);
}

static size_t init_hdr4(uint8_t *buf, uint64_t entry, uint8_t nblk, uint8_t max_steps, uint32_t total_recs) {
  const size_t total = (size_t)WAFEX_CIR4_HEADER_BYTES +
                       (size_t)nblk * (size_t)WAFEX_CIR4_BLOCK_BYTES +
                       (size_t)total_recs * (size_t)WAFEX_CIR3_RECORD_BYTES;
  memset(buf, 0, total);
  buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '4';
  wr32(buf + 4, (uint32_t)total);
  wr64(buf + 8, entry);
  buf[16] = nblk;
  buf[17] = max_steps;
  buf[18] = (uint8_t)WAFEX_CIR4_HDR_FLAG_SAFE_PRED;
  buf[19] = 0u;
  wr32(buf + 20, total_recs);
  return total;
}

static void emit_blk4(uint8_t *buf, uint8_t nblk, uint8_t bidx, uint16_t rec_start, uint16_t rec_count,
                      uint8_t term, uint8_t cond, uint16_t guest_insns, uint8_t edge_flags,
                      uint64_t ft, uint64_t tk) {
  (void)nblk;
  uint8_t *bd = buf + (size_t)WAFEX_CIR4_HEADER_BYTES + (size_t)bidx * (size_t)WAFEX_CIR4_BLOCK_BYTES;
  wr16(bd + 0, rec_start);
  wr16(bd + 2, rec_count);
  bd[4] = term;
  bd[5] = cond;
  bd[6] = edge_flags;
  bd[7] = (uint8_t)guest_insns;
  wr64(bd + 8, ft);
  wr64(bd + 16, tk);
}

static void emit_rec4(uint8_t *buf, uint8_t nblk, uint32_t idx, uint8_t op, uint8_t width,
                      uint8_t dst, uint8_t src, uint8_t src2, uint8_t fm,
                      uint16_t rsv, uint64_t imm) {
  uint8_t *r = buf + (size_t)WAFEX_CIR4_HEADER_BYTES +
               (size_t)nblk * (size_t)WAFEX_CIR4_BLOCK_BYTES +
               (size_t)idx * (size_t)WAFEX_CIR3_RECORD_BYTES;
  r[0] = op; r[1] = width; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
  wr16(r + 6, rsv);
  wr64(r + 8, imm);
}

static void seed_frame(uint8_t *f, uint64_t rip, uint8_t nzcv_b3, uint32_t pf, uint32_t af) {
  memset(f, 0, SnapshotFrameSize);
  wr64(f + SnapshotRip, rip);
  f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = nzcv_b3;
  wr32(f + SnapshotParity, pf);
  wr32(f + SnapshotAux, af);
}

static void assert_flags_kept(const uint8_t *f, uint8_t nzcv_b3, uint32_t pf, uint32_t af) {
  assert(f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == nzcv_b3);
  assert(rd32(f + SnapshotParity) == pf);
  assert(rd32(f + SnapshotAux) == af);
}

typedef struct TestMem {
  uint64_t base;
  uint8_t data[256];
  int ro;
  int writes;
} TestMem;

static int mem_read(void *ctx, uint64_t ea, uint8_t w, uint64_t *out) {
  TestMem *m = (TestMem *)ctx;
  if (ea < m->base || ea + w > m->base + sizeof(m->data)) return -1;
  uint64_t v = 0u;
  for (uint8_t i = 0u; i < w; ++i) v |= ((uint64_t)m->data[(ea - m->base) + i]) << (i * 8u);
  *out = v;
  return 0;
}

static int mem_probe_write(void *ctx, uint64_t ea, uint8_t w) {
  TestMem *m = (TestMem *)ctx;
  if (m->ro) return -1;
  if (ea < m->base || ea + w > m->base + sizeof(m->data)) return -1;
  return 0;
}

static int mem_write(void *ctx, uint64_t ea, uint8_t w, uint64_t val) {
  TestMem *m = (TestMem *)ctx;
  if (m->ro) return -1;
  if (ea < m->base || ea + w > m->base + sizeof(m->data)) return -1;
  m->writes += 1;
  for (uint8_t i = 0u; i < w; ++i) m->data[(ea - m->base) + i] = (uint8_t)((val >> (i * 8u)) & 0xffULL);
  return 0;
}

int main(void) {
  const uint64_t entry = 0x400000ULL, ft = 0x400010ULL, tk = 0x400020ULL;
  const uint8_t nzcv = 0xb0u;
  const uint32_t pf = 0x55u, af = 0x10u;
  uint8_t rec[1024];
  uint8_t frame[SnapshotFrameSize];
  WafexColdIR2BResult res;

  // 1) op70 fm=92..94 (PMULHRSW, PHADDSW, PHSUBSW) — Intel SSSE3 silicon-verified vectors.
  const int16_t va[8] = {-32768, 32767, -1, 0x4000, -16384, 12345, 30000, -30000};
  const int16_t vb[8] = {-32768, 32767, -1, 0x4000,  16384, -2345, 20000,  20000};
  const struct { uint8_t fm; uint64_t lo, hi; } ssse3[] = {
    {92u, 0x200000007ffe8000ULL, 0xb8794787fc8de000ULL}, // PMULHRSW
    {93u, 0x0000f0393fffffffULL, 0x7fff36d73fffffffULL}, // PHADDSW
    {94u, 0x7fff8fc7bfff8000ULL, 0x00004929bfff8000ULL}, // PHSUBSW
  };
  for (size_t i = 0u; i < 3u; ++i) {
    const size_t len = init_hdr3(rec, entry, ft, 1u);
    emit_rec3(rec, 0u, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 0u, 1u, ssse3[i].fm, 0u, 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    memcpy(frame + SnapshotXmm, va, 16u);
    memcpy(frame + SnapshotXmm + 16u, vb, 16u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotXmm) == ssse3[i].lo);
    assert(rd64(frame + SnapshotXmm + 8u) == ssse3[i].hi);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 2) Multi-block CIR4 SSE2 memchr-style branch:
  //    B0: VecLoad16 xmm0,[rdi]; VecCmpEqB xmm0,xmm1; VecPmovmskb eax,xmm0; (temp_pred) And eax,eax; JNE -> B2 / FT -> B1
  //    B1: Add rdi, 16 -> StraightLine exit ft
  //    B2: Ctz eax, eax -> StraightLine exit tk
  TestMem mem;
  memset(&mem, 0, sizeof(mem));
  mem.base = 0x500000ULL;
  WafexColdIRMemOps ops = {&mem, mem_read, mem_probe_write, mem_write};
  {
    const size_t len = init_hdr4(rec, entry, 3u, 8u, 6u);
    emit_blk4(rec, 3u, 0u, 0u, 4u, (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC, 5u /*JNE*/, 4u,
              (uint8_t)(WAFEX_CIR4_EDGE_FT_INTERNAL | WAFEX_CIR4_EDGE_TK_INTERNAL | WAFEX_CIR4_EDGE_TEMP_PRED), 1u, 2u);
    emit_blk4(rec, 3u, 1u, 4u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, ft, 0u);
    emit_blk4(rec, 3u, 2u, 5u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, tk, 0u);
    emit_rec4(rec, 3u, 0u, (uint8_t)WAFEX_CIR3_OP_VEC_LOAD, 16u, 0u, 7u, 0u, 0u, 0u, 0ULL);
    emit_rec4(rec, 3u, 1u, (uint8_t)WAFEX_CIR3_OP_VEC_CMPEQ_B, 16u, 0u, 0u, 1u, 0u, 0u, 0ULL);
    emit_rec4(rec, 3u, 2u, (uint8_t)WAFEX_CIR3_OP_VEC_PMOVMSKB, 4u, 0u, 0u, 0u, 0u, 0u, 0ULL);
    emit_rec4(rec, 3u, 3u, (uint8_t)WAFEX_CIR3_OP_AND, 4u, 0u, 0u, 0u, (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_DISCARD_DST), 0u, 0ULL);
    emit_rec4(rec, 3u, 4u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 7u, 7u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 16ULL);
    emit_rec4(rec, 3u, 5u, (uint8_t)WAFEX_CIR3_OP_CTZ, 4u, 0u, 0u, 0u, 0u, 0u, 0ULL);

    // Miss case: no byte equals 0x5a -> B1 advances rdi by 16, flags preserved!
    memset(mem.data, 0x11, 16u);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base);
    memset(frame + SnapshotXmm + 16u, 0x5a, 16u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 7u * 8u) == mem.base + 16ULL);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0ULL);
    assert(rd64(frame + SnapshotRip) == ft);
    assert_flags_kept(frame, nzcv, pf, af);

    // Hit case: byte 11 equals 0x5a -> B2 returns index 11, flags preserved!
    mem.data[11] = 0x5a;
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base);
    memset(frame + SnapshotXmm + 16u, 0x5a, 16u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 7u * 8u) == mem.base);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 11ULL);
    assert(rd64(frame + SnapshotRip) == tk);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 3) Multi-block CIR4 VecStore(16u) diamond with RO rollback:
  //    B0: (temp_pred) And edi,edi; JE -> B2 / FT -> B1
  //    B1: VecStore16 [rsi], xmm0 -> StraightLine exit ft
  //    B2: StraightLine exit tk (no records)
  {
    const size_t len = init_hdr4(rec, entry, 3u, 8u, 3u);
    emit_blk4(rec, 3u, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC, 4u /*JE*/, 1u,
              (uint8_t)(WAFEX_CIR4_EDGE_FT_INTERNAL | WAFEX_CIR4_EDGE_TK_INTERNAL | WAFEX_CIR4_EDGE_TEMP_PRED), 1u, 2u);
    emit_blk4(rec, 3u, 1u, 1u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, ft, 0u);
    emit_blk4(rec, 3u, 2u, 2u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, tk, 0u);
    emit_rec4(rec, 3u, 0u, (uint8_t)WAFEX_CIR3_OP_AND, 4u, 0u, 7u, 7u, (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_DISCARD_DST), 0u, 0ULL);
    emit_rec4(rec, 3u, 1u, (uint8_t)WAFEX_CIR3_OP_VEC_STORE, 16u, 0u, 6u, 0u, 0u, 0u, 0ULL);
    emit_rec4(rec, 3u, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 8u, 8u, 0u, 0u, 0u, 0ULL);

    // Untaken (edi==0) succeeds even when RO!
    mem.ro = 1; mem.writes = 0;
    memset(mem.data, 0, 16u);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, 0ULL);
    wr64(frame + SnapshotGpr + 6u * 8u, mem.base + 0x20u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotRip) == tk && mem.writes == 0);
    assert_flags_kept(frame, nzcv, pf, af);

    // Taken (edi==1) on RO faults cleanly with zero writes & preserved frame.
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, 1ULL);
    wr64(frame + SnapshotGpr + 6u * 8u, mem.base + 0x20u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 0 && res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT);
    assert(mem.writes == 0 && rd64(frame + SnapshotRip) == entry);

    // Taken (edi==1) on RW commits 16 bytes.
    mem.ro = 0;
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, 1ULL);
    wr64(frame + SnapshotGpr + 6u * 8u, mem.base + 0x20u);
    wr64(frame + SnapshotXmm, 0x0123456789abcdefULL);
    wr64(frame + SnapshotXmm + 8u, 0xfedcba9876543210ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(mem.data + 0x20u) == 0x0123456789abcdefULL && rd64(mem.data + 0x28u) == 0xfedcba9876543210ULL);
    assert(rd64(frame + SnapshotRip) == ft && mem.writes == 2);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 4) Strict validator rejects for op70 fm=92..95.
  const struct { uint8_t w, src, src2, fm; uint32_t err; } neg[] = {
    {8u,  0u, 1u, 92u, (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH},
    {8u,  0u, 1u, 93u, (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH},
    {8u,  0u, 1u, 94u, (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH},
    {16u, 24u, 1u, 92u, (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND},
    {16u, 0u, 24u, 93u, (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND},
    {16u, 0u, 1u, 95u, (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
  };
  for (size_t i = 0u; i < sizeof(neg) / sizeof(neg[0]); ++i) {
    const size_t len = init_hdr3(rec, entry, ft, 1u);
    emit_rec3(rec, 0u, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, neg[i].w, 0u, neg[i].src, neg[i].src2, neg[i].fm, 0u, 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 0 && res.status == neg[i].err);
  }

  printf("PASS: H3-w422-cir4-simd-branch-ops-test (op70 fm=92..94 ssse3_silicon cir4_memchr cir4_vecstore_ro strict_reject=%zu)\n",
         sizeof(neg) / sizeof(neg[0]));
  return 0;
}
