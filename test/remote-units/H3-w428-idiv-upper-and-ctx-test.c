// SPDX-License-Identifier: MIT
// H3 W428 unit test:
//   1) Cir3Op::DivRem (33u) signed HAS_UPPER (fm=0xa0/0xe0/0xa1/0xe1):
//      w=1|2|4|8, all 4 sign combinations (+/+, -/+, +/-, -/-), wide dividends,
//      INT*_MIN / 1 valid, INT*_MIN / -1 #DE, +q overflow, -q overflow, d==0, -2^(2W-1) overflow,
//      exact pre-mutation rollback after pending Store + GPR write, aliasing.
//   2) Strict reject sweep: bad width, reserved!=0 without HAS_UPPER, reserved>=64,
//      undef temp upper slot, bad fm bits.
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

static void seed_frame(uint8_t *f, uint64_t rip) {
  memset(f, 0, SnapshotFrameSize);
  wr64(f + SnapshotRip, rip);
}

typedef struct TestMem {
  uint8_t page[4096];
  uint64_t base;
  uint32_t writes;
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
  return (ea >= m->base && ea + width <= m->base + sizeof(m->page)) ? 0 : -1;
}
static int mem_write(void *ctx, uint64_t ea, uint8_t width, uint64_t val) {
  TestMem *m = (TestMem *)ctx;
  if (mem_probe_write(ctx, ea, width) != 0) return -1;
  memcpy(m->page + (ea - m->base), &val, width);
  m->writes += 1u;
  return 0;
}

static uint32_t run_one(uint8_t *buf, size_t len, uint8_t *frame, TestMem *mem,
                        WafexColdIR2BResult *res) {
  WafexColdIRMemOps ops = {mem, mem_read, mem_probe_write, mem_write};
  memset(res, 0, sizeof(*res));
  (void)WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 16u, &ops, res);
  return res->status;
}

static void check_idiv(uint8_t w, uint64_t hi, uint64_t lo, uint64_t d,
                       uint32_t exp_status, uint64_t exp_q, uint64_t exp_r) {
  const uint64_t kEntry = 0x1000ULL, kFt = 0x1008ULL;
  uint8_t buf[256], frame[SnapshotFrameSize];
  TestMem mem;
  WafexColdIR2BResult res;
  memset(&mem, 0, sizeof(mem));
  mem.base = 0x20000ULL;
  const size_t len = init_hdr3(buf, kEntry, kFt, 3u);
  emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, w, 62u, 0u, 1u, 0xa0u, 2u, 0u);
  emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, w, 2u, 0u, 1u, 0xe0u, 2u, 0u);
  emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 0u, 62u, 0u, 0u, 0u, 0u);
  seed_frame(frame, kEntry);
  wr64(frame + SnapshotGpr + 2u * 8u, hi);
  wr64(frame + SnapshotGpr + 0u * 8u, lo);
  wr64(frame + SnapshotGpr + 1u * 8u, d);
  assert(run_one(buf, len, frame, &mem, &res) == exp_status);
  if (exp_status == (uint32_t)WAFEX_CIR3_OK) {
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == exp_q);
    assert(rd64(frame + SnapshotGpr + 2u * 8u) == exp_r);
  } else {
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == lo);
    assert(rd64(frame + SnapshotGpr + 2u * 8u) == hi);
    assert(rd64(frame + SnapshotGpr + 1u * 8u) == d);
  }
}

static void check_idiv_no_upper(uint8_t w, uint64_t lo, uint64_t d,
                                uint32_t exp_status, uint64_t exp_q, uint64_t exp_r) {
  const uint64_t kEntry = 0x1000ULL, kFt = 0x1008ULL;
  uint8_t buf[256], frame[SnapshotFrameSize];
  TestMem mem;
  WafexColdIR2BResult res;
  memset(&mem, 0, sizeof(mem));
  mem.base = 0x20000ULL;
  const size_t len = init_hdr3(buf, kEntry, kFt, 3u);
  emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, w, 62u, 0u, 1u, 0x20u, 0u, 0u);
  emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, w, 2u, 0u, 1u, 0x60u, 0u, 0u);
  emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, (w < 4u ? 4u : w), 0u, 62u, 0u, 0u, 0u, 0u);
  seed_frame(frame, kEntry);
  wr64(frame + SnapshotGpr + 0u * 8u, lo);
  wr64(frame + SnapshotGpr + 1u * 8u, d);
  wr64(frame + SnapshotGpr + 2u * 8u, 0x5555555555555555ULL);
  assert(run_one(buf, len, frame, &mem, &res) == exp_status);
  if (exp_status == (uint32_t)WAFEX_CIR3_OK) {
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == exp_q);
    assert(rd64(frame + SnapshotGpr + 2u * 8u) == exp_r);
  } else {
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == lo);
    assert(rd64(frame + SnapshotGpr + 1u * 8u) == d);
    assert(rd64(frame + SnapshotGpr + 2u * 8u) == 0x5555555555555555ULL);
  }
}

int main(void) {
  const uint64_t kEntry = 0x1000ULL, kFt = 0x1008ULL;
  uint8_t buf[256], frame[SnapshotFrameSize];
  TestMem mem;
  WafexColdIR2BResult res;

  // 1) All 4 widths (w=8,4,2,1): sign combos, wide dividends, INT_MIN/1, #DE overflow & div0.
  check_idiv(8u, 0ULL, 7ULL, 2ULL, WAFEX_CIR3_OK, 3ULL, 1ULL);
  check_idiv(8u, ~0ULL, ~6ULL, 2ULL, WAFEX_CIR3_OK, ~2ULL, ~0ULL);
  check_idiv(8u, 0ULL, 7ULL, ~1ULL, WAFEX_CIR3_OK, ~2ULL, 1ULL);
  check_idiv(8u, ~0ULL, ~6ULL, ~1ULL, WAFEX_CIR3_OK, 3ULL, ~0ULL);
  check_idiv(8u, ~0ULL, 7ULL, 3ULL, WAFEX_CIR3_OK, 0xaaaaaaaaaaaaaaadULL, 0ULL);
  check_idiv(8u, 0ULL, 0xfffffffffffffffbULL, ~2ULL, WAFEX_CIR3_OK, 0xaaaaaaaaaaaaaaadULL, 2ULL);
  check_idiv(8u, ~0ULL, 0x8000000000000000ULL, 1ULL, WAFEX_CIR3_OK, 0x8000000000000000ULL, 0ULL);
  check_idiv(8u, ~0ULL, 0x8000000000000000ULL, ~0ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);
  check_idiv(8u, 0x8000000000000000ULL, 0ULL, 0x8000000000000000ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);
  check_idiv(8u, 1ULL, 0ULL, 2ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);
  check_idiv(8u, 0xfffffffffffffffeULL, 0xfffffffffffffffeULL, 2ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);
  check_idiv(8u, 0ULL, 9ULL, 0ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);

  check_idiv(4u, 0xffffffffULL, 0x80000000ULL, 1ULL, WAFEX_CIR3_OK, 0x80000000ULL, 0ULL);
  check_idiv(4u, 0xffffffffULL, 0x80000000ULL, 0xffffffffULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);
  check_idiv(4u, 0xffffffffULL, 7ULL, 3ULL, WAFEX_CIR3_OK, 0xaaaaaaadULL, 0ULL);
  check_idiv(4u, 0ULL, 0xfffffffbULL, 0xfffffffdULL, WAFEX_CIR3_OK, 0xaaaaaaadULL, 2ULL);
  check_idiv(4u, 1ULL, 0ULL, 2ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);
  check_idiv(4u, 0xfffffffeULL, 0xfffffffeULL, 2ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);

  check_idiv(2u, 0xffffULL, 0x8000ULL, 1ULL, WAFEX_CIR3_OK, 0x8000ULL, 0ULL);
  check_idiv(2u, 0xffffULL, 0x8000ULL, 0xffffULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);
  check_idiv(2u, 0xffffULL, 7ULL, 3ULL, WAFEX_CIR3_OK, 0xaaadULL, 0ULL);
  check_idiv(2u, 1ULL, 0ULL, 2ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);
  check_idiv(2u, 0xfffeULL, 0xfffeULL, 2ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);

  check_idiv(1u, 0xffULL, 0x80ULL, 1ULL, WAFEX_CIR3_OK, 0x80ULL, 0ULL);
  check_idiv(1u, 0xffULL, 0x80ULL, 0xffULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);
  check_idiv(1u, 0xffULL, 7ULL, 3ULL, WAFEX_CIR3_OK, 0xadULL, 0ULL);
  check_idiv(1u, 1ULL, 0ULL, 2ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);
  check_idiv(1u, 0xfeULL, 0xfeULL, 2ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);

  // 2) Pre-mutation rollback after pending Store + GPR write on signed #DE.
  {
    memset(&mem, 0, sizeof(mem));
    mem.base = 0x20000ULL;
    const uint64_t sent = 0x123456789abcdef0ULL;
    wr64(mem.page + 0x20u, sent);
    const size_t len = init_hdr3(buf, kEntry, kFt, 3u);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 3u, 0u, 0u, 0u);
    emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_CONST, 8u, 6u, 0u, 0u, 1u, 0u, 0xdeadULL);
    emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 0u, 0xa1u, 2u, ~0ULL);
    seed_frame(frame, kEntry);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x20u);
    wr64(frame + SnapshotGpr + 3u * 8u, 0xaaaaaaaaaaaaaaaaULL);
    wr64(frame + SnapshotGpr + 6u * 8u, 0x555ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, ~0ULL);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x8000000000000000ULL);
    assert(run_one(buf, len, frame, &mem, &res) == (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT);
    assert(mem.writes == 0u && rd64(mem.page + 0x20u) == sent);
    assert(rd64(frame + SnapshotGpr + 6u * 8u) == 0x555ULL);
  }

  // 3) Strict reject sweep.
  {
    memset(&mem, 0, sizeof(mem));
    mem.base = 0x20000ULL;
    const size_t len = init_hdr3(buf, kEntry, kFt, 1u);
    seed_frame(frame, kEntry);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 1u, 0x20u, 2u, 0u);
    assert(run_one(buf, len, frame, &mem, &res) == (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 1u, 0u, 0u, 1u, 0x20u, 0u, 0u);
    assert(run_one(buf, len, frame, &mem, &res) == (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 1u, 0xa0u, 64u, 0u);
    assert(run_one(buf, len, frame, &mem, &res) == (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 1u, 0xa0u, 30u, 0u);
    assert(run_one(buf, len, frame, &mem, &res) == (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 1u, 0xa2u, 2u, 0u);
    assert(run_one(buf, len, frame, &mem, &res) == (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE);
  }

  // 4) H3 W437: signed no-Upper DivRem (RA-folded cqo; idiv rcx / cdq; idiv ecx).
  check_idiv_no_upper(8u, (uint64_t)(-10LL), 3ULL, WAFEX_CIR3_OK, (uint64_t)(-3LL), (uint64_t)(-1LL));
  check_idiv_no_upper(8u, 0x8000000000000000ULL, 1ULL, WAFEX_CIR3_OK, 0x8000000000000000ULL, 0ULL);
  check_idiv_no_upper(8u, 0x8000000000000000ULL, ~0ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);
  check_idiv_no_upper(8u, 7ULL, 0ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);
  check_idiv_no_upper(4u, (uint64_t)(uint32_t)(-10), 3ULL, WAFEX_CIR3_OK, (uint64_t)(uint32_t)(-3), (uint64_t)(uint32_t)(-1));
  check_idiv_no_upper(4u, 0x80000000ULL, 1ULL, WAFEX_CIR3_OK, 0x80000000ULL, 0ULL);
  check_idiv_no_upper(4u, 0x80000000ULL, 0xffffffffULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);
  check_idiv_no_upper(4u, 7ULL, 0ULL, WAFEX_CIR3_ERR_DIV_FAULT, 0ULL, 0ULL);

  printf("PASS H3-w428-idiv-upper-and-ctx-test\n");
  return 0;
}
