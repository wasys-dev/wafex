// SPDX-License-Identifier: MIT
// H3 W427 unit test:
//   1) Cir3Op::CheckAlign (77u): w=4|8, aligned pass, misaligned -> ERR_MEM_PROBE_FAULT,
//      rollback before mutation (preceding Store + GPR/flag writes discarded).
//   2) Cir3Op::DivRem (33u) HAS_UPPER (0x80): w=1|2|4|8, reg & imm divisor, Q & R,
//      hi==0, hi<d (incl. UINT64_MAX edge), hi==d/hi>d/d==0 -> ERR_DIV_FAULT rollback,
//      aliasing (dst==src/src2/up_slot).
//   3) Strict reject sweep: invalid align (0, 1, 3, 6, 12), bad width/fm/dst/src2/rsv,
//      HAS_UPPER+SIGNED, non-zero reserved without HAS_UPPER, undef temp upper slot.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ColdIR2BExecute.h"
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

static WafexColdIRMemOps make_mem_ops(TestMem *m) {
  WafexColdIRMemOps ops;
  ops.ctx = m;
  ops.read = mem_read;
  ops.probe_write = mem_probe_write;
  ops.write = mem_write;
  return ops;
}

static uint32_t run_one(uint8_t *buf, size_t len, uint8_t *frame, TestMem *mem,
                        WafexColdIR2BResult *res, int strict) {
  WafexColdIRMemOps ops = make_mem_ops(mem);
  memset(res, 0, sizeof(*res));
  (void)strict;
  (void)WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 16u, &ops, res);
  return res->status;
}

int main(void) {
  const uint64_t kEntry = 0x1000ULL;
  const uint64_t kFt = 0x1008ULL;
  uint8_t buf[512];
  uint8_t frame[SnapshotFrameSize];
  TestMem mem;
  WafexColdIR2BResult res;

  // 1) CheckAlign pass + misaligned fault rollback before preceding store & GPR mutation.
  {
    memset(&mem, 0, sizeof(mem));
    mem.base = 0x20000ULL;
    const uint64_t sent_mem = 0x1122334455667788ULL;
    wr64(mem.page + 0x20u, sent_mem);

    const size_t len = init_hdr3(buf, kEntry, kFt, 3u);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 0u, 0u, 0u, 0u);
    emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_CONST, 8u, 3u, 0u, 0u, 1u, 0u, 0xdeadULL);
    emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_CHECK_ALIGN, 8u, 0u, 6u, 0u, 0u, 0u, 16ULL);

    // Aligned case succeeds and commits store + GPR.
    seed_frame(frame, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x9988776655443322ULL);
    wr64(frame + SnapshotGpr + 6u * 8u, mem.base + 0x40u);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x20u);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x555ULL);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_OK);
    assert(rd64(mem.page + 0x20u) == 0x9988776655443322ULL);
    assert(rd64(frame + SnapshotGpr + 3u * 8u) == 0xdeadULL);
    assert(mem.writes == 1u);

    // Misaligned case fails closed and rolls back pending store + GPR write.
    wr64(mem.page + 0x20u, sent_mem);
    mem.writes = 0u;
    seed_frame(frame, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 0xaaaaaaaaaaaaaaaaULL);
    wr64(frame + SnapshotGpr + 6u * 8u, mem.base + 0x48u);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x20u);
    wr64(frame + SnapshotGpr + 3u * 8u, 0x777ULL);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT);
    assert(mem.writes == 0u);
    assert(rd64(mem.page + 0x20u) == sent_mem);
    assert(rd64(frame + SnapshotGpr + 3u * 8u) == 0x777ULL);

    // 32-bit width ignores upper 32 bits of addr slot.
    emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_CHECK_ALIGN, 4u, 0u, 6u, 0u, 0u, 0u, 16ULL);
    seed_frame(frame, kEntry);
    wr64(frame + SnapshotGpr + 6u * 8u, 0xdeadbeef00000040ULL);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x20u);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_OK);

    seed_frame(frame, kEntry);
    wr64(frame + SnapshotGpr + 6u * 8u, 0xdeadbeef00000044ULL);
    wr64(frame + SnapshotGpr + 7u * 8u, mem.base + 0x20u);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_MEM_PROBE_FAULT);
  }

  // 2) DivRem HAS_UPPER across widths 1/2/4/8, edge cases, overflow, div0, aliasing.
  {
    memset(&mem, 0, sizeof(mem));
    mem.base = 0x20000ULL;

    // 64-bit Q & R: (UINT64_MAX-1 : UINT64_MAX) / UINT64_MAX == (UINT64_MAX, UINT64_MAX-1)
    {
      const size_t len = init_hdr3(buf, kEntry, kFt, 3u);
      emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 18u, 0u, 1u, 0x80u, 2u, 0u);
      emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 2u, 0u, 1u, 0xc0u, 2u, 0u);
      emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 0u, 18u, 0u, 0u, 0u, 0u);
      seed_frame(frame, kEntry);
      wr64(frame + SnapshotGpr + 2u * 8u, UINT64_MAX - 1ULL);
      wr64(frame + SnapshotGpr + 0u * 8u, UINT64_MAX);
      wr64(frame + SnapshotGpr + 1u * 8u, UINT64_MAX);
      assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_OK);
      assert(rd64(frame + SnapshotGpr + 0u * 8u) == UINT64_MAX);
      assert(rd64(frame + SnapshotGpr + 2u * 8u) == UINT64_MAX - 1ULL);
    }

    // 64-bit Q exact + remainder: (1 : 0) / 3 == (0x5555555555555555, 1)
    {
      const size_t len = init_hdr3(buf, kEntry, kFt, 3u);
      emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 62u, 0u, 1u, 0x80u, 2u, 0u);
      emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 2u, 0u, 1u, 0xc0u, 2u, 0u);
      emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 0u, 62u, 0u, 0u, 0u, 0u);
      seed_frame(frame, kEntry);
      wr64(frame + SnapshotGpr + 2u * 8u, 1ULL);
      wr64(frame + SnapshotGpr + 0u * 8u, 0ULL);
      wr64(frame + SnapshotGpr + 1u * 8u, 3ULL);
      assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_OK);
      assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0x5555555555555555ULL);
      assert(rd64(frame + SnapshotGpr + 2u * 8u) == 1ULL);

      // Quotient overflow: hi == d -> ERR_DIV_FAULT, zero mutation.
      seed_frame(frame, kEntry);
      wr64(frame + SnapshotGpr + 2u * 8u, 3ULL);
      wr64(frame + SnapshotGpr + 0u * 8u, 9ULL);
      wr64(frame + SnapshotGpr + 1u * 8u, 3ULL);
      assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT);
      assert(rd64(frame + SnapshotGpr + 0u * 8u) == 9ULL);
      assert(rd64(frame + SnapshotGpr + 2u * 8u) == 3ULL);

      // Quotient overflow: hi > d -> ERR_DIV_FAULT.
      seed_frame(frame, kEntry);
      wr64(frame + SnapshotGpr + 2u * 8u, 4ULL);
      wr64(frame + SnapshotGpr + 0u * 8u, 9ULL);
      wr64(frame + SnapshotGpr + 1u * 8u, 3ULL);
      assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT);

      // Div by zero -> ERR_DIV_FAULT.
      seed_frame(frame, kEntry);
      wr64(frame + SnapshotGpr + 2u * 8u, 0ULL);
      wr64(frame + SnapshotGpr + 0u * 8u, 9ULL);
      wr64(frame + SnapshotGpr + 1u * 8u, 0ULL);
      assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT);

      // Aliasing: div rdx where hi == d (5) -> overflow; also check dst==src==src2==up_slot.
      emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 62u, 0u, 2u, 0x80u, 2u, 0u);
      emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 2u, 0u, 2u, 0xc0u, 2u, 0u);
      seed_frame(frame, kEntry);
      wr64(frame + SnapshotGpr + 2u * 8u, 5ULL);
      wr64(frame + SnapshotGpr + 0u * 8u, 17ULL);
      assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT);

      // Aliasing: lo=rax(0), hi=rcx(1), d=rdx(2), outQ=rax(0), outR=rcx(1) -> (1:0)/3.
      emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 62u, 0u, 2u, 0x80u, 1u, 0u);
      emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 1u, 0u, 2u, 0xc0u, 1u, 0u);
      emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 0u, 62u, 0u, 0u, 0u, 0u);
      seed_frame(frame, kEntry);
      wr64(frame + SnapshotGpr + 0u * 8u, 0ULL);
      wr64(frame + SnapshotGpr + 1u * 8u, 1ULL);
      wr64(frame + SnapshotGpr + 2u * 8u, 3ULL);
      assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_OK);
      assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0x5555555555555555ULL);
      assert(rd64(frame + SnapshotGpr + 1u * 8u) == 1ULL);
      assert(rd64(frame + SnapshotGpr + 2u * 8u) == 3ULL);
    }

    // 64-bit imm divisor (fm=0x81): (1:0) / 3 == 0x5555555555555555
    {
      const size_t len = init_hdr3(buf, kEntry, kFt, 1u);
      emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 0u, 0x81u, 2u, 3ULL);
      seed_frame(frame, kEntry);
      wr64(frame + SnapshotGpr + 2u * 8u, 1ULL);
      wr64(frame + SnapshotGpr + 0u * 8u, 0ULL);
      assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_OK);
      assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0x5555555555555555ULL);
    }

    // Widths 4, 2, 1 with non-zero upper and overflow check.
    {
      const uint8_t widths[3] = {4u, 2u, 1u};
      const uint64_t hi_v[3] = {0x1ULL, 0x1ULL, 0x1ULL};
      const uint64_t lo_v[3] = {0x00000005ULL, 0x0005ULL, 0x05ULL};
      const uint64_t d_v[3]  = {0x00000003ULL, 0x0003ULL, 0x03ULL};
      const uint64_t eq_v[3] = {0x55555557ULL, 0x5557ULL, 0x57ULL};
      const uint64_t er_v[3] = {0ULL, 0ULL, 0ULL};
      for (int i = 0; i < 3; ++i) {
        const size_t len = init_hdr3(buf, kEntry, kFt, 3u);
        emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, widths[i], 62u, 0u, 1u, 0x80u, 2u, 0u);
        emit_rec3(buf, 1u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, widths[i], 2u, 0u, 1u, 0xc0u, 2u, 0u);
        emit_rec3(buf, 2u, (uint8_t)WAFEX_CIR3_OP_COPY, 8u, 0u, 62u, 0u, 0u, 0u, 0u);
        seed_frame(frame, kEntry);
        wr64(frame + SnapshotGpr + 2u * 8u, 0xdead000000000000ULL | hi_v[i]);
        wr64(frame + SnapshotGpr + 0u * 8u, 0xbeef000000000000ULL | lo_v[i]);
        wr64(frame + SnapshotGpr + 1u * 8u, 0xcafe000000000000ULL | d_v[i]);
        assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_OK);
        assert(rd64(frame + SnapshotGpr + 0u * 8u) == eq_v[i]);
        assert(rd64(frame + SnapshotGpr + 2u * 8u) == er_v[i]);

        // Overflow (hi == d) rejected.
        seed_frame(frame, kEntry);
        wr64(frame + SnapshotGpr + 2u * 8u, d_v[i]);
        wr64(frame + SnapshotGpr + 0u * 8u, lo_v[i]);
        wr64(frame + SnapshotGpr + 1u * 8u, d_v[i]);
        assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_DIV_FAULT);
      }
    }
  }

  // 3) Strict reject sweep.
  {
    memset(&mem, 0, sizeof(mem));
    mem.base = 0x20000ULL;
    const size_t len = init_hdr3(buf, kEntry, kFt, 1u);
    const uint64_t bad_aligns[5] = {0ULL, 1ULL, 3ULL, 6ULL, 12ULL};
    for (int i = 0; i < 5; ++i) {
      emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CHECK_ALIGN, 8u, 0u, 6u, 0u, 0u, 0u, bad_aligns[i]);
      seed_frame(frame, kEntry);
      assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND);
    }
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CHECK_ALIGN, 2u, 0u, 6u, 0u, 0u, 0u, 16ULL);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CHECK_ALIGN, 8u, 0u, 6u, 0u, 1u, 0u, 16ULL);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CHECK_ALIGN, 8u, 1u, 6u, 0u, 0u, 0u, 16ULL);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CHECK_ALIGN, 8u, 0u, 6u, 1u, 0u, 0u, 16ULL);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_BAD_OPERAND);
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CHECK_ALIGN, 8u, 0u, 6u, 0u, 0u, 1u, 16ULL);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED);

    // DivRem HAS_UPPER + SIGNED (0xa0) now supported in H3 W511 (128/64 IDIVQ).
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 1u, 0xa0u, 2u, 0u);
    seed_frame(frame, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, (uint64_t)-100LL);
    wr64(frame + SnapshotGpr + 1u * 8u, 7ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, UINT64_MAX);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == (uint64_t)-14LL);
    // DivRem invalid reserved flags bit (bit 1) still rejected.
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 1u, 0x82u, 2u, 0u);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_BAD_FLAGS_MODE);
    // DivRem without HAS_UPPER + nonzero reserved rejected.
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 1u, 0x00u, 2u, 0u);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED);
    // DivRem HAS_UPPER + reserved >= 64 rejected.
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 1u, 0x80u, 64u, 0u);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_BAD_RESERVED);
    // DivRem without HAS_UPPER + width=1 rejected.
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 1u, 0u, 0u, 1u, 0x00u, 0u, 0u);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_BAD_WIDTH);
    // DivRem HAS_UPPER + undef temp upper slot rejected.
    emit_rec3(buf, 0u, (uint8_t)WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 0u, 1u, 0x80u, 30u, 0u);
    assert(run_one(buf, len, frame, &mem, &res, 1) == (uint32_t)WAFEX_CIR3_ERR_UNDEF_TEMP);
  }

  printf("PASS H3-w427-align-and-udiv-upper-test\n");
  return 0;
}
