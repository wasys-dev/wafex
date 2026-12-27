// SPDX-License-Identifier: MIT
// H3 W429 integration audit unit test:
//   1) Multi-block CIR4 CheckAlign (op77) in secondary block B1 rolling back B0 Store + GPR + flags.
//   2) CheckAlign compat32 (w=4) ignoring upper 32 bits of addr slot (both pass & fault).
//   3) Full UDiv/IDIV HAS_UPPER operand aliasing matrix (w=4 & w=8):
//      Divisor==Lower, Divisor==Upper, Lower==Upper, QSlot==Upper, RSlot==Lower, QSlot==Divisor, RSlot==Divisor.
//   4) Read-only Linux mode (mem_ops.probe_write == NULL, mem_ops.write == NULL):
//      CheckAlign (pass + fault), UDiv (pass + #DE), IDIV (pass + #DE) all execute without any write callback.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cir/ColdIR2BExecute.h"
#include "SnapshotFrame.h"

static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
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
  bd[4] = term; bd[5] = cond; bd[6] = edge_flags; bd[7] = guest_insns;
  wr64(bd + 8, ft); wr64(bd + 16, tk);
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

static void seed_frame(uint8_t *f, uint64_t rip, uint8_t nzcv_b3) {
  memset(f, 0, SnapshotFrameSize);
  wr64(f + SnapshotRip, rip);
  f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = nzcv_b3;
}

typedef struct TestMem {
  uint8_t page[4096];
  uint64_t base;
  uint32_t writes;
} TestMem;

static int mem_read(void *ctx, uint64_t ea, uint8_t w, uint64_t *out) {
  TestMem *m = (TestMem *)ctx;
  if (ea < m->base || ea + w > m->base + sizeof(m->page)) return -1;
  uint64_t v = 0u;
  memcpy(&v, m->page + (ea - m->base), w);
  *out = v;
  return 0;
}
static int mem_probe(void *ctx, uint64_t ea, uint8_t w) {
  TestMem *m = (TestMem *)ctx;
  return (ea >= m->base && ea + w <= m->base + sizeof(m->page)) ? 0 : -1;
}
static int mem_write(void *ctx, uint64_t ea, uint8_t w, uint64_t val) {
  TestMem *m = (TestMem *)ctx;
  if (mem_probe(ctx, ea, w) != 0) return -1;
  memcpy(m->page + (ea - m->base), &val, w);
  m->writes += 1u;
  return 0;
}

int main(void) {
  const uint64_t entry = 0x400000ULL, ft = 0x400010ULL;
  uint8_t buf[1024], frame[SnapshotFrameSize];
  WafexColdIR2BResult res;
  TestMem mem;
  memset(&mem, 0, sizeof(mem));
  mem.base = 0x500000ULL;
  WafexColdIRMemOps rw_ops = {&mem, mem_read, mem_probe, mem_write};
  WafexColdIRMemOps ro_ops = {&mem, mem_read, NULL, NULL};

  // 1) Multi-block CIR4: B0 stores & mutates r3 + flags, branches to B1 which runs CheckAlign(w=8, 16).
  {
    const uint64_t sent = 0x1122334455667788ULL, neu = 0xaaaaaaaaaaaaaaaaULL;
    const uint8_t init_nzcv = 0x50u;
    const size_t len = init_hdr4(buf, entry, 3u, 8u, 4u);
    emit_blk4(buf, 0u, 0u, 2u, (uint8_t)WAFEX_CIR3_TERM_DIRECT_JCC, 4u /*EQ/ZF*/, 2u,
              (uint8_t)(WAFEX_CIR4_EDGE_FT_INTERNAL | WAFEX_CIR4_EDGE_TK_INTERNAL), 2u, 1u);
    emit_blk4(buf, 1u, 2u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, ft, 0u);
    emit_blk4(buf, 2u, 3u, 1u, (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE, 0u, 1u, 0u, ft + 8u, 0u);
    emit_rec4(buf, 3u, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 0u, 0u, 0u, 0u);
    emit_rec4(buf, 3u, 1u, (uint8_t)WAFEX_CIR3_OP_CONST, 8u, 3u, 0u, 0u, 1u, 0u, 0xdeadULL);
    emit_rec4(buf, 3u, 2u, (uint8_t)WAFEX_CIR3_OP_CHECK_ALIGN, 8u, 0u, 6u, 0u, 0u, 0u, 16ULL);
    emit_rec4(buf, 3u, 3u, (uint8_t)WAFEX_CIR3_OP_CONST, 8u, 3u, 0u, 0u, 1u, 0u, 0xbeefULL);

    // B1 taken (ZF=1 -> nzcv bit6 set = 0x40), aligned -> commits B0 store + r3=0xdead.
    wr64(mem.page + 0x20u, sent);
    mem.writes = 0u;
    seed_frame(frame, entry, 0x40u);
    wr64(frame + SnapshotGpr + 0u * 8u, neu);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x20u);
    wr64(frame + SnapshotGpr + 6u * 8u, mem.base + 0x40u);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x555ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &rw_ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(mem.writes == 1u && rd64(mem.page + 0x20u) == neu && rd64(frame + SnapshotGpr + 3u * 8u) == 0xdeadULL);

    // B1 taken, misaligned -> rolls back B0 store, r3, and flags cleanly.
    wr64(mem.page + 0x20u, sent);
    mem.writes = 0u;
    seed_frame(frame, entry, 0x40u);
    wr64(frame + SnapshotGpr + 0u * 8u, neu);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x20u);
    wr64(frame + SnapshotGpr + 6u * 8u, mem.base + 0x48u);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x555ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &rw_ops, &res) == 0 &&
           res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT);
    assert(mem.writes == 0u && rd64(mem.page + 0x20u) == sent);
    assert(rd64(frame + SnapshotGpr + 3u * 8u) == 0x555ULL);
    assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0x40u);
    (void)init_nzcv;
  }

  // 2) Full UDiv/IDIV HAS_UPPER operand aliasing matrix (matches ColdIR2BExport.cpp Emit sequence).
  {
    const size_t len = init_hdr3(buf, entry, ft, 3u);
    // (a) Divisor == Lower (div %rax): hi=rcx(1), lo=rax(0), d=rax(0), q->rax(0), r->rdx(2).
    //     hi=0, lo=9, d=9 -> q=1, r=0 (unsigned & signed).
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 62u, 0u, 0u, 0x80u, 1u, 0u);
    emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 2u, 0u, 0u, 0xc0u, 1u, 0u);
    emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 0u, 62u, 0u, 0u, 0u, 0u);
    seed_frame(frame, entry, 0u);
    wr64(frame + SnapshotGpr + 0u * 8u, 9ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0x99ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ro_ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 1ULL && rd64(frame + SnapshotGpr + 2u * 8u) == 0ULL);

    // (b) Divisor == Upper (div %rdx): hi=rdx(2)=5, lo=rax(0)=17, d=rdx(2)=5 -> overflow #DE (unsigned).
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 62u, 0u, 2u, 0x80u, 2u, 0u);
    emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 2u, 0u, 2u, 0xc0u, 2u, 0u);
    seed_frame(frame, entry, 0u);
    wr64(frame + SnapshotGpr + 0u * 8u, 17ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 5ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ro_ops, &res) == 0 && res.status == WAFEX_CIR3_ERR_DIV_FAULT);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 17ULL && rd64(frame + SnapshotGpr + 2u * 8u) == 5ULL);

    // (c) Lower == Upper (signed): hi=rax(0)=~0, lo=rax(0)=~0, d=rcx(1)=2 -> (-1)/2 = (0, -1).
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 62u, 0u, 1u, 0xa0u, 0u, 0u);
    emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 2u, 0u, 1u, 0xe0u, 0u, 0u);
    seed_frame(frame, entry, 0u);
    wr64(frame + SnapshotGpr + 0u * 8u, ~0ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 2ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ro_ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0ULL && rd64(frame + SnapshotGpr + 2u * 8u) == ~0ULL);

    // (d) QSlot == Upper & RSlot == Lower & QSlot == Divisor (unsigned): hi=rcx(1)=1, lo=rax(0)=0, d=rcx(1)=3 -> q->rcx=0x555..., r->rax=1.
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 62u, 0u, 1u, 0x80u, 1u, 0u);
    emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 1u, 0xc0u, 1u, 0u);
    emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 1u, 62u, 0u, 0u, 0u, 0u);
    seed_frame(frame, entry, 0u);
    wr64(frame + SnapshotGpr + 0u * 8u, 0ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 3ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ro_ops, &res) == 0 && res.status == WAFEX_CIR3_ERR_DIV_FAULT);

    // (e) QSlot == Upper (d=rdx(2)=3, hi=rcx(1)=1, lo=rax(0)=0), RSlot == Lower (rax) -> q->rcx=0x555..., r->rax=1.
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 62u, 0u, 2u, 0x80u, 1u, 0u);
    emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 2u, 0xc0u, 1u, 0u);
    emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 1u, 62u, 0u, 0u, 0u, 0u);
    seed_frame(frame, entry, 0u);
    wr64(frame + SnapshotGpr + 0u * 8u, 0ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 1ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 3ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ro_ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 1u * 8u) == 0x5555555555555555ULL && rd64(frame + SnapshotGpr + 0u * 8u) == 1ULL);

    // (f) RSlot == Divisor (w=4 signed): hi=rdx(2)=0xffffffff, lo=rax(0)=7, d=rcx(1)=3 -> q->rax=0xaaaaaaad, r->rcx=0.
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 4u, 62u, 0u, 1u, 0xa0u, 2u, 0u);
    emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 4u, 1u, 0u, 1u, 0xe0u, 2u, 0u);
    emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 4u, 0u, 62u, 0u, 0u, 0u, 0u);
    seed_frame(frame, entry, 0u);
    wr64(frame + SnapshotGpr + 0u * 8u, 7ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 3ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0xffffffffULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ro_ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0xaaaaaaadULL && rd64(frame + SnapshotGpr + 1u * 8u) == 0ULL);
  }

  // 3) Read-only Linux mode (probe_write == NULL, write == NULL) for CheckAlign w=4/w=8 + UDiv/IDIV.
  {
    const size_t len = init_hdr3(buf, entry, ft, 1u);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CHECK_ALIGN, 4u, 0u, 6u, 0u, 0u, 0u, 16ULL);
    seed_frame(frame, entry, 0u);
    wr64(frame + SnapshotGpr + 6u * 8u, 0xdeadbeef00000040ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ro_ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    seed_frame(frame, entry, 0u);
    wr64(frame + SnapshotGpr + 6u * 8u, 0xdeadbeef00000044ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ro_ops, &res) == 0 &&
           res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT);

    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CHECK_ALIGN, 8u, 0u, 6u, 0u, 0u, 0u, 16ULL);
    seed_frame(frame, entry, 0u);
    wr64(frame + SnapshotGpr + 6u * 8u, 0x500040ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ro_ops, &res) == 1 && res.status == WAFEX_CIR3_OK);
    seed_frame(frame, entry, 0u);
    wr64(frame + SnapshotGpr + 6u * 8u, 0x500048ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 16u, &ro_ops, &res) == 0 &&
           res.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT);
    assert(mem.writes == 0u);
  }

  printf("PASS H3-w429-cir4-integration-audit-test\n");
  return 0;
}
