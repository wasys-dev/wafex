// SPDX-License-Identifier: MIT
// H3 W439 unit test:
//   1) Proves why dead-flag pruning must NOT strip WritePF from Add/Sub/And/Or/Xor while AF is live
//      (AF = (af_raw ^ pf_raw) & 0x10u).
//   2) Verifies CIR4 multi-block atomicity & zero-mutation rollback across buffered Store in B0
//      followed by fault/exhaustion in B1:
//        (a) insufficient budget
//        (b) CheckAlign fault
//        (c) DivRem #DE fault
//        (d) RO/unmapped Store fault
//        (e) loop max_steps exhaustion (ERR_STEP_LIMIT)
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cir/ColdIR2BExecute.h"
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

static size_t init_hdr4(uint8_t *buf, uint64_t entry, uint8_t nblk, uint8_t max_steps, uint32_t recs) {
  const size_t total = (size_t)WAFEX_CIR4_HEADER_BYTES + (size_t)nblk * (size_t)WAFEX_CIR4_BLOCK_BYTES +
                       (size_t)recs * (size_t)WAFEX_CIR3_RECORD_BYTES;
  memset(buf, 0, total);
  buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '4';
  wr32(buf + 4, (uint32_t)total);
  wr64(buf + 8, entry);
  buf[16] = nblk;
  buf[17] = max_steps;
  buf[18] = (uint8_t)WAFEX_CIR4_HDR_FLAG_SAFE_PRED;
  buf[19] = 0u;
  wr32(buf + 20, recs);
  return total;
}

static void emit_blk4(uint8_t *buf, uint32_t idx, uint16_t rec_start, uint16_t rec_count,
                      uint8_t term_kind, uint8_t cond_kind, uint8_t edge_flags, uint8_t insns,
                      uint64_t ft, uint64_t tk) {
  uint8_t *b = buf + (size_t)WAFEX_CIR4_HEADER_BYTES + (size_t)idx * (size_t)WAFEX_CIR4_BLOCK_BYTES;
  wr16(b + 0, rec_start);
  wr16(b + 2, rec_count);
  b[4] = term_kind; b[5] = cond_kind; b[6] = edge_flags; b[7] = insns;
  wr64(b + 8, ft);
  wr64(b + 16, tk);
}

static void emit_rec_at(uint8_t *base, uint32_t idx, uint8_t op, uint8_t width,
                        uint8_t dst, uint8_t src, uint8_t src2, uint8_t fm,
                        uint16_t rsv, uint64_t imm) {
  uint8_t *r = base + (size_t)idx * (size_t)WAFEX_CIR3_RECORD_BYTES;
  r[0] = op; r[1] = width; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
  wr16(r + 6, rsv);
  wr64(r + 8, imm);
}

typedef struct TestMem {
  uint8_t page[4096];
  uint64_t base;
  uint32_t writes;
  int readonly;
} TestMem;

static int mem_read(void *ctx, uint64_t ea, uint8_t width, uint64_t *out_val) {
  TestMem *m = (TestMem *)ctx;
  if (ea < m->base || ea + width > m->base + sizeof(m->page)) return -1;
  uint64_t v = 0u;
  memcpy(&v, m->page + (ea - m->base), width);
  *out_val = v;
  return 0;
}
static int mem_probe_write(void *ctx, uint64_t ea, uint8_t width) {
  TestMem *m = (TestMem *)ctx;
  if (m->readonly) return -1;
  return (ea >= m->base && ea + width <= m->base + sizeof(m->page)) ? 0 : -1;
}
static int mem_write(void *ctx, uint64_t ea, uint8_t width, uint64_t val) {
  TestMem *m = (TestMem *)ctx;
  if (mem_probe_write(ctx, ea, width) != 0) return -1;
  memcpy(m->page + (ea - m->base), &val, width);
  m->writes += 1u;
  return 0;
}

static uint32_t arch_af(const uint8_t *frame) {
  return ((rd32(frame + SnapshotAux) ^ rd32(frame + SnapshotParity)) & 0x10u) != 0u ? 1u : 0u;
}

static void check_cir4_rollback(uint8_t *buf, size_t len, uint8_t *frame, TestMem *mem,
                                uint32_t budget, uint32_t exp_status, uint64_t sentinel) {
  WafexColdIRMemOps ops = {mem, mem_read, mem_probe_write, mem_write};
  WafexColdIR2BResult res;
  uint8_t orig_frame[SnapshotFrameSize];
  memcpy(orig_frame, frame, SnapshotFrameSize);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, budget, &ops, &res) == 0);
  assert(res.status == exp_status);
  assert(mem->writes == 0u);
  assert(rd64(mem->page + 0x40u) == sentinel);
  assert(memcmp(frame, orig_frame, SnapshotFrameSize) == 0);
}

int main(void) {
  const uint64_t kEntry = 0x1000ULL, kFt = 0x1010ULL;
  uint8_t buf[512], frame[SnapshotFrameSize];
  TestMem mem;

  /* 1. PF/AF dead-flag pruning invariant:
   *    Add(0x08, 0x08, WRITE_NZCV|WRITE_PF|WRITE_AF) -> res=0x10, AF=1.
   *    Followed by StorePf(0x10). With WritePF kept, AF==1; stripping WritePF yields AF==0! */
  {
    WafexColdIR2BResult res;
    uint8_t f_keep[SnapshotFrameSize], f_strip[SnapshotFrameSize];
    size_t len = init_hdr3(buf, kEntry, kFt, 2u);
    uint8_t *rb = buf + WAFEX_CIR3_HEADER_BYTES;
    emit_rec_at(rb, 0u, (uint8_t)WAFEX_CIR3_OP_ADD, 4u, 0u, 0u, 1u,
                (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF | WAFEX_CIR3_FM_WRITE_AF), 0u, 0u);
    emit_rec_at(rb, 1u, (uint8_t)WAFEX_CIR3_OP_STORE_PF, 1u, 0u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 0x10u);
    memset(f_keep, 0, sizeof(f_keep));
    wr64(f_keep + SnapshotRip, kEntry);
    wr64(f_keep + SnapshotGpr + 0u * 8u, 0x08ULL);
    wr64(f_keep + SnapshotGpr + 1u * 8u, 0x08ULL);
    wr32(f_keep + SnapshotParity, 0x00u);
    wr32(f_keep + SnapshotAux, 0x00u);
    memcpy(f_strip, f_keep, sizeof(f_strip));

    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(f_keep, SnapshotFrameSize, buf, len, 16u, NULL, &res) == 1);
    assert(arch_af(f_keep) == 1u);

    emit_rec_at(rb, 0u, (uint8_t)WAFEX_CIR3_OP_ADD, 4u, 0u, 0u, 1u,
                (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_AF), 0u, 0u);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(f_strip, SnapshotFrameSize, buf, len, 16u, NULL, &res) == 1);
    assert(arch_af(f_strip) == 0u); /* Proves stripping WritePF while LiveAf==1 corrupts AF! */
  }

  /* 2. CIR4 multi-block rollback suite: B0 stores + mutates GPR/XMM/NZCV, then branches to B1. */
  const uint64_t kSent = 0x123456789abcdef0ULL;
  uint8_t *rb4 = buf + WAFEX_CIR4_HEADER_BYTES + 2u * WAFEX_CIR4_BLOCK_BYTES;

  /* 2a. Insufficient budget in B1 after buffered store in B0. */
  {
    memset(&mem, 0, sizeof(mem)); mem.base = 0x20000ULL; wr64(mem.page + 0x40u, kSent);
    size_t len = init_hdr4(buf, kEntry, 2u, 4u, 3u);
    emit_blk4(buf, 0u, 0u, 2u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL, 2u, 1u, 0u);
    emit_blk4(buf, 1u, 2u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 0u, 2u, kFt, 0u);
    emit_rec_at(rb4, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 1u, 0u, 0u, 0u);
    emit_rec_at(rb4, 1u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 0u, (uint8_t)(WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_WRITE_NZCV), 0u, 1u);
    emit_rec_at(rb4, 2u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 5u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 10ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0xdeadbeefULL);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x40u);
    check_cir4_rollback(buf, len, frame, &mem, 3u, (uint32_t)WAFEX_CIR3_ERR_INSUFFICIENT_BUDGET, kSent);
  }

  /* 2b. CheckAlign fault in B1 after buffered store in B0. */
  {
    memset(&mem, 0, sizeof(mem)); mem.base = 0x20000ULL; wr64(mem.page + 0x40u, kSent);
    size_t len = init_hdr4(buf, kEntry, 2u, 4u, 2u);
    emit_blk4(buf, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL, 1u, 1u, 0u);
    emit_blk4(buf, 1u, 1u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 0u, 1u, kFt, 0u);
    emit_rec_at(rb4, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 1u, 0u, 0u, 0u);
    emit_rec_at(rb4, 1u, (uint8_t)WAFEX_CIR3_OP_CHECK_ALIGN, 8u, 0u, 6u, 0u, 0u, 0u, 16u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 1u * 8u, 0xdeadbeefULL);
    wr64(frame + SnapshotGpr + 6u * 8u, mem.base + 0x48u);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x40u);
    check_cir4_rollback(buf, len, frame, &mem, 8u, (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT, kSent);
  }

  /* 2c. DivRem #DE fault in B1 after buffered store in B0. */
  {
    memset(&mem, 0, sizeof(mem)); mem.base = 0x20000ULL; wr64(mem.page + 0x40u, kSent);
    size_t len = init_hdr4(buf, kEntry, 2u, 4u, 2u);
    emit_blk4(buf, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL, 1u, 1u, 0u);
    emit_blk4(buf, 1u, 1u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 0u, 1u, kFt, 0u);
    emit_rec_at(rb4, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 1u, 0u, 0u, 0u);
    emit_rec_at(rb4, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 2u, 0x20u, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x8000000000000000ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0xdeadbeefULL);
    wr64(frame + SnapshotGpr + 2u * 8u, ~0ULL);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x40u);
    check_cir4_rollback(buf, len, frame, &mem, 8u, (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT, kSent);
  }

  /* 2d. Unmapped Store fault in B1 after valid buffered store in B0. */
  {
    memset(&mem, 0, sizeof(mem)); mem.base = 0x20000ULL; wr64(mem.page + 0x40u, kSent);
    size_t len = init_hdr4(buf, kEntry, 2u, 4u, 2u);
    emit_blk4(buf, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL, 1u, 1u, 0u);
    emit_blk4(buf, 1u, 1u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 0u, 1u, kFt, 0u);
    emit_rec_at(rb4, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 1u, 0u, 0u, 0u);
    emit_rec_at(rb4, 1u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 6u, 1u, 0u, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 1u * 8u, 0xdeadbeefULL);
    wr64(frame + SnapshotGpr + 6u * 8u, 0x90000ULL); /* unmapped */
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x40u);
    check_cir4_rollback(buf, len, frame, &mem, 8u, (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT, kSent);
  }

  /* 2e. Loop max_steps exhaustion (ERR_STEP_LIMIT) after buffered stores in B0/B1. */
  {
    memset(&mem, 0, sizeof(mem)); mem.base = 0x20000ULL; wr64(mem.page + 0x40u, kSent);
    size_t len = init_hdr4(buf, kEntry, 2u, 3u, 2u);
    emit_blk4(buf, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, (uint8_t)WAFEX_CIR4_EDGE_FT_INTERNAL, 1u, 1u, 0u);
    emit_blk4(buf, 1u, 1u, 1u, (uint8_t)WAFEX_CIR3_TERM_DIRECT_JMP, 0u, (uint8_t)WAFEX_CIR4_EDGE_TK_INTERNAL, 1u, kFt, 0u);
    emit_rec_at(rb4, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 1u, 0u, 0u, 0u);
    emit_rec_at(rb4, 1u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 1u, 1u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 1u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 1u * 8u, 0xdeadbeefULL);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x40u);
    check_cir4_rollback(buf, len, frame, &mem, 16u, (uint32_t)WAFEX_CIR3_ERR_STEP_LIMIT, kSent);
  }

  printf("PASS H3-w439-cir4-block-boundary-soundness-test\n");
  return 0;
}
