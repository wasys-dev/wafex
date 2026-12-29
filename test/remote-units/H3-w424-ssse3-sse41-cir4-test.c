// SPDX-License-Identifier: MIT
// H3 W424 unit test:
//   1) Intel silicon-verified SSE4.1 min/max (PMINSD/PMAXSD/PMINUD/PMAXUD/PMINUW/PMAXUW)
//      via op70 VEC_ALU_EXT fm=1..4 (w=2|4), boundary signed/unsigned edges, zero flags.
//   2) Multi-block CIR4 memcmp-style 16-byte vector compare-and-branch (equal -> 0, diff -> 1).
//   3) Multi-block CIR4 conditional SIMD pminsd/pmaxsd selection (cmp+jge across blocks).
//   4) Strict validator rejects.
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

static void emit_blk4(uint8_t *buf, uint8_t bidx, uint16_t rec_start, uint16_t rec_count,
                      uint8_t term, uint8_t cond, uint8_t guest_insns, uint8_t edge_flags,
                      uint64_t ft, uint64_t tk) {
  uint8_t *bd = buf + (size_t)WAFEX_CIR4_HEADER_BYTES + (size_t)bidx * (size_t)WAFEX_CIR4_BLOCK_BYTES;
  wr16(bd + 0, rec_start);
  wr16(bd + 2, rec_count);
  bd[4] = term;
  bd[5] = cond;
  bd[6] = edge_flags;
  bd[7] = guest_insns;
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
  uint8_t data[128];
} TestMem;

static int mem_read(void *ctx, uint64_t ea, uint8_t w, uint64_t *out) {
  TestMem *m = (TestMem *)ctx;
  if (ea < m->base || ea + w > m->base + sizeof(m->data)) return -1;
  uint64_t v = 0u;
  for (uint8_t i = 0u; i < w; ++i) v |= ((uint64_t)m->data[(ea - m->base) + i]) << (i * 8u);
  *out = v;
  return 0;
}
static int mem_probe(void *ctx, uint64_t ea, uint8_t w) {
  TestMem *m = (TestMem *)ctx;
  return (ea >= m->base && ea + w <= m->base + sizeof(m->data)) ? 0 : -1;
}
static int mem_write(void *ctx, uint64_t ea, uint8_t w, uint64_t val) {
  TestMem *m = (TestMem *)ctx;
  if (ea < m->base || ea + w > m->base + sizeof(m->data)) return -1;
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

  // 1) Intel SSE4.1 silicon-verified PMINSD/PMAXSD/PMINUD/PMAXUD/PMINUW/PMAXUW (op70 fm=1..4).
  const uint64_t va[2] = {0x800000007fffffffULL, 0xffffffff00000001ULL};
  const uint64_t vb[2] = {0x0000000180000001ULL, 0x00000000fffffffeULL};
  const struct { uint8_t w, fm; uint64_t lo, hi; } mm[] = {
    {4u, 3u, 0x8000000080000001ULL, 0xfffffffffffffffeULL}, // PMINSD
    {4u, 4u, 0x000000017fffffffULL, 0x0000000000000001ULL}, // PMAXSD
    {4u, 1u, 0x000000017fffffffULL, 0x0000000000000001ULL}, // PMINUD
    {4u, 2u, 0x8000000080000001ULL, 0xfffffffffffffffeULL}, // PMAXUD
    {2u, 1u, 0x000000007fff0001ULL, 0x0000000000000001ULL}, // PMINUW
    {2u, 2u, 0x800000018000ffffULL, 0xfffffffffffffffeULL}, // PMAXUW
  };
  for (size_t i = 0u; i < sizeof(mm) / sizeof(mm[0]); ++i) {
    const size_t len = init_hdr3(rec, entry, ft, 1u);
    emit_rec3(rec, 0u, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, mm[i].w, 0u, 0u, 1u, mm[i].fm, 0u, 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    memcpy(frame + SnapshotXmm, va, 16u);
    memcpy(frame + SnapshotXmm + 16u, vb, 16u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotXmm) == mm[i].lo && rd64(frame + SnapshotXmm + 8u) == mm[i].hi);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 2) Multi-block CIR4 memcmp-style 16-byte vector compare-and-branch.
  TestMem mem;
  memset(&mem, 0, sizeof(mem));
  mem.base = 0x500000ULL;
  WafexColdIRMemOps ops = {&mem, mem_read, mem_probe, mem_write};
  {
    const size_t len = init_hdr4(rec, entry, 3u, 8u, 7u);
    emit_blk4(rec, 0u, 0u, 5u, (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC, 5u /*JNE*/, 5u,
              (uint8_t)(WAFEX_CIR4_EDGE_FT_INTERNAL | WAFEX_CIR4_EDGE_TK_INTERNAL | WAFEX_CIR4_EDGE_TEMP_PRED), 1u, 2u);
    emit_blk4(rec, 1u, 5u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, ft, 0u);
    emit_blk4(rec, 2u, 6u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, tk, 0u);
    emit_rec4(rec, 3u, 0u, (uint8_t)WAFEX_CIR3_OP_VEC_LOAD, 16u, 0u, 7u, 0u, 0u, 0u, 0ULL);
    emit_rec4(rec, 3u, 1u, (uint8_t)WAFEX_CIR3_OP_VEC_LOAD, 16u, 1u, 6u, 0u, 0u, 0u, 0ULL);
    emit_rec4(rec, 3u, 2u, (uint8_t)WAFEX_CIR3_OP_VEC_CMPEQ_B, 16u, 0u, 0u, 1u, 0u, 0u, 0ULL);
    emit_rec4(rec, 3u, 3u, (uint8_t)WAFEX_CIR3_OP_VEC_PMOVMSKB, 4u, 0u, 0u, 0u, 0u, 0u, 0ULL);
    emit_rec4(rec, 3u, 4u, (uint8_t)WAFEX_CIR3_OP_SUB, 4u, 0u, 0u, 0u,
              (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_DISCARD_DST | WAFEX_CIR3_FM_IMM_MODE), 0u, 0xffffULL);
    emit_rec4(rec, 3u, 5u, (uint8_t)WAFEX_CIR3_OP_CONST, 4u, 0u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 0ULL);
    emit_rec4(rec, 3u, 6u, (uint8_t)WAFEX_CIR3_OP_CONST, 4u, 0u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 1ULL);

    // Equal buffers -> eax = 0, exit ft, flags preserved.
    for (size_t i = 0u; i < 16u; ++i) { mem.data[i] = (uint8_t)(i + 1u); mem.data[32u + i] = (uint8_t)(i + 1u); }
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base);
    wr64(frame + SnapshotGpr + 6u * 8u, mem.base + 32u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0ULL && rd64(frame + SnapshotRip) == ft);
    assert_flags_kept(frame, nzcv, pf, af);

    // Differing byte 15 -> eax = 1, exit tk, flags preserved.
    mem.data[32u + 15u] ^= 1u;
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base);
    wr64(frame + SnapshotGpr + 6u * 8u, mem.base + 32u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 1ULL && rd64(frame + SnapshotRip) == tk);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 3) Multi-block CIR4 conditional SIMD pminsd/pmaxsd selection (cmp ecx, edx; jge -> pmaxsd / else pminsd).
  {
    const size_t len = init_hdr4(rec, entry, 3u, 8u, 3u);
    emit_blk4(rec, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC, 13u /*JGE*/, 1u,
              (uint8_t)(WAFEX_CIR4_EDGE_FT_INTERNAL | WAFEX_CIR4_EDGE_TK_INTERNAL | WAFEX_CIR4_EDGE_TEMP_PRED), 1u, 2u);
    emit_blk4(rec, 1u, 1u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, ft, 0u);
    emit_blk4(rec, 2u, 2u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, tk, 0u);
    emit_rec4(rec, 3u, 0u, (uint8_t)WAFEX_CIR3_OP_SUB, 4u, 0u, 1u, 2u,
              (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_DISCARD_DST), 0u, 0ULL);
    emit_rec4(rec, 3u, 1u, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 4u, 0u, 0u, 1u, 3u /*PMINSD*/, 0u, 0ULL);
    emit_rec4(rec, 3u, 2u, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 4u, 0u, 0u, 1u, 4u /*PMAXSD*/, 0u, 0ULL);

    // ecx=-1 < edx=0 -> pminsd
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 1u * 8u, 0xffffffffULL); wr64(frame + SnapshotGpr + 2u * 8u, 0ULL);
    memcpy(frame + SnapshotXmm, va, 16u); memcpy(frame + SnapshotXmm + 16u, vb, 16u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotXmm) == mm[0].lo && rd64(frame + SnapshotXmm + 8u) == mm[0].hi && rd64(frame + SnapshotRip) == ft);
    assert_flags_kept(frame, nzcv, pf, af);

    // ecx=0 >= edx=-1 -> pmaxsd
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 1u * 8u, 0ULL); wr64(frame + SnapshotGpr + 2u * 8u, 0xffffffffULL);
    memcpy(frame + SnapshotXmm, va, 16u); memcpy(frame + SnapshotXmm + 16u, vb, 16u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotXmm) == mm[1].lo && rd64(frame + SnapshotXmm + 8u) == mm[1].hi && rd64(frame + SnapshotRip) == tk);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 4) Strict validator rejects on op70 fm=1..4.
  const struct { uint8_t w, src, src2, fm; uint32_t err; } neg[] = {
    {16u, 0u, 1u, 1u, (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH},
    {16u, 0u, 1u, 3u, (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH},
    {4u, 24u, 1u, 4u, (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND},
    {4u, 0u, 24u, 2u, (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND},
  };
  for (size_t i = 0u; i < sizeof(neg) / sizeof(neg[0]); ++i) {
    const size_t len = init_hdr3(rec, entry, ft, 1u);
    emit_rec3(rec, 0u, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, neg[i].w, 0u, neg[i].src, neg[i].src2, neg[i].fm, 0u, 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 0 && res.status == neg[i].err);
  }

  printf("PASS: H3-w424-ssse3-sse41-cir4-test (sse41_minmax_silicon=6 cir4_memcmp cir4_minmax strict_reject=%zu)\n",
         sizeof(neg) / sizeof(neg[0]));
  return 0;
}
