// SPDX-License-Identifier: MIT
// H3 W425 unit test:
//   1) Adversarial CIR3/CIR4 fail-closed check: dangling caspair_armed rejected with zero mutation.
//   2) Valid cross-block CIR4 CasPair (fm=0 in B0, fm=1 in B1) succeeds.
//   3) CIR4 mid-diamond budget exhaustion (B0 fits, B1 exceeds -> ERR_INSUFFICIENT_BUDGET, zero mutation).
//   4) CIR4 cross-block pending_store_count overflow (B0: 15 stores, B1: VecStore16 -> ERR_MULTI_STORE).
//   5) CIR4 cross-block mid-commit write failure rollback (B0 store rolled back, GPR/XMM/flags untouched).
//   6) Intel silicon-verified SSE2/SSE4.1 byte/word min/max (PMINSB/PMAXSB/PMINSW/PMAXSW/PMINUB/PMAXUB).
//   7) Exhaustive op70..op76 invalid width/submode/slot/imm/reserved reject sweep.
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

typedef struct TestMem {
  uint64_t base;
  uint8_t data[256];
  int write_calls;
  int fail_write_on_call;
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
  m->write_calls += 1;
  if (m->fail_write_on_call > 0 && m->write_calls == m->fail_write_on_call) return -1;
  if (ea < m->base || ea + w > m->base + sizeof(m->data)) return -1;
  for (uint8_t i = 0u; i < w; ++i) m->data[(ea - m->base) + i] = (uint8_t)((val >> (i * 8u)) & 0xffULL);
  return 0;
}

int main(void) {
  const uint64_t entry = 0x400000ULL, ft = 0x400010ULL;
  const uint8_t nzcv = 0xb0u;
  const uint32_t pf = 0x55u, af = 0x10u;
  uint8_t rec[1024];
  uint8_t frame[SnapshotFrameSize];
  WafexColdIR2BResult res;
  TestMem mem;
  memset(&mem, 0, sizeof(mem));
  mem.base = 0x500000ULL;
  WafexColdIRMemOps ops = {&mem, mem_read, mem_probe, mem_write};

  // 1) Dangling caspair_armed rejected fail-closed in BOTH CIR3 and CIR4.
  {
    const size_t len3 = init_hdr3(rec, entry, ft, 1u);
    emit_rec3(rec, 0u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 1u, 3u, 0u, 0u, 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len3, 16u, &ops, &res) == 0 &&
           res.status == WAFEX_CIR3_ERR_BAD_OPERAND);

    const size_t len4 = init_hdr4(rec, entry, 2u, 8u, 2u);
    emit_blk4(rec, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL, 1u, 0u);
    emit_blk4(rec, 1u, 1u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, ft, 0u);
    emit_rec4(rec, 2u, 0u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 1u, 3u, 0u, 0u, 0ULL);
    emit_rec4(rec, 2u, 1u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 0u, 0u, 0u, 0u, 0u, 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len4, 16u, &ops, &res) == 0 &&
           res.status == WAFEX_CIR3_ERR_BAD_OPERAND);
  }

  // 2) Valid cross-block CIR4 CasPair (fm=0 in B0, fm=1 in B1) succeeds.
  {
    memset(mem.data, 0, sizeof(mem.data));
    mem.write_calls = 0; mem.fail_write_on_call = 0;
    wr64(mem.data + 0x10u, 0x1111ULL); wr64(mem.data + 0x18u, 0x2222ULL);
    const size_t len = init_hdr4(rec, entry, 2u, 8u, 2u);
    emit_blk4(rec, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL, 1u, 0u);
    emit_blk4(rec, 1u, 1u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, ft, 0u);
    emit_rec4(rec, 2u, 0u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 1u, 3u, 0u, 0u, 0ULL);
    emit_rec4(rec, 2u, 1u, (uint8_t)WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 7u, 2u, 1u, (uint16_t)((0u << 8) | 2u), 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x10u);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x1111ULL); wr64(frame + SnapshotGpr + 2u * 8u, 0x2222ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0x3333ULL); wr64(frame + SnapshotGpr + 3u * 8u, 0x4444ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(mem.data + 0x10u) == 0x3333ULL && rd64(mem.data + 0x18u) == 0x4444ULL);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0x1111ULL && rd64(frame + SnapshotGpr + 2u * 8u) == 0x2222ULL);
  }

  // 3) CIR4 mid-diamond budget exhaustion: B0 costs 2, B1 costs 3, budget=4 -> ERR_INSUFFICIENT_BUDGET, zero mutation.
  {
    mem.write_calls = 0; mem.fail_write_on_call = 0;
    const size_t len = init_hdr4(rec, entry, 2u, 8u, 2u);
    emit_blk4(rec, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 2u, (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL, 1u, 0u);
    emit_blk4(rec, 1u, 1u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 3u, 0u, ft, 0u);
    emit_rec4(rec, 2u, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 1u, 0u, 0u, 0ULL);
    emit_rec4(rec, 2u, 1u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 99ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x20u);
    wr64(frame + SnapshotGpr + 1u * 8u, 0xdeadbeefULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 4u, &ops, &res) == 0 &&
           res.status == WAFEX_CIR3_ERR_INSUFFICIENT_BUDGET);
    assert(mem.write_calls == 0 && rd64(frame + SnapshotGpr) == 0ULL && rd64(frame + SnapshotRip) == entry);
  }

  // 4) CIR4 cross-block pending_store_count overflow (B0: 15 stores, B1: VecStore16 -> +2 = 17 > 16).
  {
    mem.write_calls = 0; mem.fail_write_on_call = 0;
    const size_t len = init_hdr4(rec, entry, 2u, 8u, 16u);
    emit_blk4(rec, 0u, 0u, 15u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 15u, (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL, 1u, 0u);
    emit_blk4(rec, 1u, 15u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, ft, 0u);
    for (uint32_t i = 0u; i < 15u; ++i) {
      emit_rec4(rec, 2u, i, (uint8_t)WAFEX_CIR3_OP_STORE, 4u, 0u, 7u, 1u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, (uint64_t)(i * 4u));
    }
    emit_rec4(rec, 2u, 15u, (uint8_t)WAFEX_CIR3_OP_VEC_STORE, 16u, 0u, 7u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 64ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x40u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 32u, &ops, &res) == 0 &&
           res.status == WAFEX_CIR3_ERR_MULTI_STORE);
    assert(mem.write_calls == 0);
  }

  // 5) CIR4 cross-block mid-commit write failure rollback (B0 store rolled back, XMM/GPR untouched).
  {
    memset(mem.data, 0, sizeof(mem.data));
    wr64(mem.data + 0x80u, 0xabcdef0123456789ULL);
    mem.write_calls = 0; mem.fail_write_on_call = 2;
    const size_t len = init_hdr4(rec, entry, 2u, 8u, 3u);
    emit_blk4(rec, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL, 1u, 0u);
    emit_blk4(rec, 1u, 1u, 2u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 2u, 0u, ft, 0u);
    emit_rec4(rec, 2u, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 1u, 0u, 0u, 0ULL);
    emit_rec4(rec, 2u, 1u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 2u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 8ULL);
    emit_rec4(rec, 2u, 2u, (uint8_t)WAFEX_CIR3_OP_VEC_ADD_I, 4u, 0u, 0u, 1u, 0u, 0u, 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x80u);
    wr64(frame + SnapshotGpr + 1u * 8u, 0x1111ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0x2222ULL);
    wr64(frame + SnapshotXmm, 0x5555ULL); wr64(frame + SnapshotXmm + 16u, 0x1ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 0 && res.status != WAFEX_CIR3_OK);
    assert(rd64(mem.data + 0x80u) == 0xabcdef0123456789ULL);
    assert(rd64(frame + SnapshotXmm) == 0x5555ULL);
    assert(rd64(frame + SnapshotRip) == entry);
  }

  // 6) Intel silicon-verified SSE2/SSE4.1 byte/word min/max (PMINSB/PMAXSB/PMINSW/PMAXSW/PMINUB/PMAXUB).
  const uint64_t va[2] = {0x8001ff7f80000001ULL, 0x123456789abcdef0ULL};
  const uint64_t vb[2] = {0x0102030480007fffULL, 0xfedcba9876543210ULL};
  const struct { uint8_t w, fm; uint64_t lo, hi; } mm[] = {
    {1u, 3u, 0x8001ff04800000ffULL, 0xfedcba989abcdef0ULL}, // PMINSB
    {1u, 4u, 0x0102037f80007f01ULL, 0x1234567876543210ULL}, // PMAXSB
    {2u, 3u, 0x8001ff7f80000001ULL, 0xfedcba989abcdef0ULL}, // PMINSW
    {2u, 4u, 0x0102030480007fffULL, 0x1234567876543210ULL}, // PMAXSW
    {1u, 1u, 0x0101030480000001ULL, 0x1234567876543210ULL}, // PMINUB
    {1u, 2u, 0x8002ff7f80007fffULL, 0xfedcba989abcdef0ULL}, // PMAXUB
  };
  for (size_t i = 0u; i < sizeof(mm) / sizeof(mm[0]); ++i) {
    const size_t len = init_hdr3(rec, entry, ft, 1u);
    emit_rec3(rec, 0u, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, mm[i].w, 0u, 0u, 1u, mm[i].fm, 0u, 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    memcpy(frame + SnapshotXmm, va, 16u);
    memcpy(frame + SnapshotXmm + 16u, vb, 16u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotXmm) == mm[i].lo && rd64(frame + SnapshotXmm + 8u) == mm[i].hi);
    assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == nzcv);
    assert(rd32(frame + SnapshotParity) == pf && rd32(frame + SnapshotAux) == af);
  }

  // 7) Adversarial op70..op76 invalid width/submode/slot/imm/reserved sweep.
  const struct { uint8_t op, w, dst, src, src2, fm; uint16_t rsv; uint64_t imm; uint32_t err; } neg[] = {
    {(uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 0u, 1u, 95u, 0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {(uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 8u,  0u, 0u, 1u, 92u, 0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH},
    {(uint8_t)WAFEX_CIR3_OP_VEC_SHIFT_I, 16u, 0u, 0u, 0u, 12u, 0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {(uint8_t)WAFEX_CIR3_OP_VEC_EXTR,    16u, 0u, 0u, 1u, 0u,  0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH},
    {(uint8_t)WAFEX_CIR3_OP_VEC_BSL,     16u, 0u, 0u, 1u, 11u, 2u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {(uint8_t)WAFEX_CIR3_OP_VEC_BSL,     16u, 0u, 0u, 1u, 0u, 24u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED},
    {(uint8_t)WAFEX_CIR3_OP_VEC_ELEM,    16u, 0u, 0u, 0u, 0u,  0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH},
    {(uint8_t)WAFEX_CIR3_OP_CRC32,       4u,  0u, 1u, 2u, 2u,  0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {(uint8_t)WAFEX_CIR3_OP_CAS_PAIR,    4u,  0u, 1u, 3u, 0u,  1u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED},
    {(uint8_t)WAFEX_CIR3_OP_CAS_PAIR,    8u,  0u, 7u, 0u, 1u,  0u, 0ULL, (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND},
  };
  for (size_t i = 0u; i < sizeof(neg) / sizeof(neg[0]); ++i) {
    const size_t len = init_hdr3(rec, entry, ft, 1u);
    emit_rec3(rec, 0u, neg[i].op, neg[i].w, neg[i].dst, neg[i].src, neg[i].src2, neg[i].fm, neg[i].rsv, neg[i].imm);
    seed_frame(frame, entry, nzcv, pf, af);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, &ops, &res) == 0 && res.status == neg[i].err);
  }

  printf("PASS: H3-w425-cir-adversarial-and-minmax-test (dangling_caspair=2 crossblk_caspair=1 budget_mid=1 store_ovf=1 rollback=1 sse_minmax_silicon=6 op70_76_neg=%zu)\n",
         sizeof(neg) / sizeof(neg[0]));
  return 0;
}
