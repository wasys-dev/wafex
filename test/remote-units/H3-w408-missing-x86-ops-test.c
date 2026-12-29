// SPDX-License-Identifier: MIT
// H3 W408: executable CIR3 lowering & exact NZCV/PF/AF equivalence tests for
// OP_ADCZERO, OP_ADCZEROWITHFLAGS, OP_ANDSHIFT/XORSHIFT/XORNSHIFT, OP_UMULL/SMULL.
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
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint8_t nzcv_byte(const uint8_t *f) { return f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET]; }
static uint32_t get_n(const uint8_t *f) { return (uint32_t)((nzcv_byte(f) >> 7) & 1u); }
static uint32_t get_z(const uint8_t *f) { return (uint32_t)((nzcv_byte(f) >> 6) & 1u); }
static uint32_t get_c_raw(const uint8_t *f) { return (uint32_t)((nzcv_byte(f) >> 5) & 1u); }
static uint32_t get_v(const uint8_t *f) { return (uint32_t)((nzcv_byte(f) >> 4) & 1u); }

static size_t init_hdr(uint8_t *buf, uint64_t entry, uint64_t ft, uint32_t recs) {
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

static void emit_rec(uint8_t *buf, uint32_t idx, uint8_t op, uint8_t width,
                     uint8_t dst, uint8_t src, uint8_t src2, uint8_t fm,
                     uint16_t rsv, uint64_t imm) {
  uint8_t *r = buf + (size_t)WAFEX_CIR3_HEADER_BYTES + (size_t)idx * (size_t)WAFEX_CIR3_RECORD_BYTES;
  r[0] = op; r[1] = width; r[2] = dst; r[3] = src; r[4] = src2; r[5] = fm;
  wr16(r + 6, rsv);
  wr64(r + 8, imm);
}

static uint64_t wmask(uint8_t w) {
  return (w == 1u) ? 0xffULL : (w == 2u) ? 0xffffULL : (w == 4u) ? 0xffffffffULL : ~0ULL;
}

static void seed_frame(uint8_t *f, uint64_t rip, uint64_t r0, uint64_t r1,
                       uint8_t nzcv_b3, uint32_t pf, uint32_t af) {
  memset(f, 0, SnapshotFrameSize);
  wr64(f + SnapshotRip, rip);
  wr64(f + SnapshotGpr + 0u * 8u, r0);
  wr64(f + SnapshotGpr + 1u * 8u, r1);
  f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = nzcv_b3;
  wr32(f + SnapshotParity, pf);
  wr32(f + SnapshotAux, af);
}

/* Exact mirror of ColdIR2BExport.cpp OP_ADCZERO & OP_ADCZEROWITHFLAGS. */
static void test_adczero(void) {
  const uint64_t pc = 0x501000ULL;
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};
  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const uint64_t m = wmask(w);
    const uint64_t sbit = (uint64_t)w * 8u - 1u;
    const uint64_t cases[4][2] = {
      {0u, 0u}, {0u, 1u}, {m, 1u}, {m >> 1, 1u},
    };
    uint8_t nofl_buf[256], fl_buf[256];
    const size_t nofl_len = init_hdr(nofl_buf, pc, pc + 4u, 1u);
    emit_rec(nofl_buf, 0u, (uint8_t)WAFEX_CIR3_OP_ADC_SBB, w, 0u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 0u);

    const size_t fl_len = init_hdr(fl_buf, pc, pc + 4u, 2u);
    emit_rec(fl_buf, 0u, (uint8_t)WAFEX_CIR3_OP_ADC_SBB, w, 0u, 0u, 0u,
             (uint8_t)(WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_WRITE_NZCV), 0u, 0u);
    emit_rec(fl_buf, 1u, (uint8_t)WAFEX_CIR3_OP_CARRY_INVERT, 4u, 0u, 0u, 0u, 0u, 0u, 0u);

    for (unsigned ci = 0; ci < 4u; ++ci) {
      const uint64_t a = cases[ci][0], cin = cases[ci][1];
      const uint64_t r = (a + cin) & m;
      const uint32_t cout = (uint32_t)(cin && r == 0u);
      const uint32_t ov = (uint32_t)((((~a) & (a ^ r)) >> sbit) & 1u);
      const uint8_t in_nzcv = cin ? 0x00u : 0x20u; /* InvertCarryIn=true: !NZCV.C == cin */
      uint8_t frame[SnapshotFrameSize];
      WafexColdIR2BResult res = {0};

      /* OP_ADCZERO preserves all flags */
      seed_frame(frame, pc, a, 0u, (uint8_t)(in_nzcv | 0x90u), 0x42u, 0x10u);
      assert(WafexColdIR2BExecute(frame, sizeof(frame), nofl_buf, nofl_len, 4u, NULL, &res) == 1);
      assert(rd64(frame + SnapshotGpr) == r);
      assert(nzcv_byte(frame) == (uint8_t)(in_nzcv | 0x90u) && rd32(frame + SnapshotParity) == 0x42u && rd32(frame + SnapshotAux) == 0x10u);

      /* OP_ADCZEROWITHFLAGS writes uninverted NZCV.C == cout, preserves PF/AF */
      seed_frame(frame, pc, a, 0u, in_nzcv, 0x55u, 0x10u);
      assert(WafexColdIR2BExecute(frame, sizeof(frame), fl_buf, fl_len, 4u, NULL, &res) == 1);
      assert(rd64(frame + SnapshotGpr) == r);
      assert(get_n(frame) == (uint32_t)((r >> sbit) & 1u));
      assert(get_z(frame) == (r == 0u ? 1u : 0u));
      assert(get_c_raw(frame) == cout);
      assert(get_v(frame) == ov);
      assert(rd32(frame + SnapshotParity) == 0x55u && rd32(frame + SnapshotAux) == 0x10u);
    }
  }
}

/* Exact mirror of ColdIR2BExport.cpp OP_ANDSHIFT / OP_XORSHIFT / OP_XORNSHIFT. */
static void test_scalar_logical_shift(void) {
  const uint64_t pc = 0x502000ULL;
  uint8_t frame[SnapshotFrameSize];
  WafexColdIR2BResult res = {0};
  uint8_t buf[256];

  /* ANDSHIFT w=8, ASR 4, dst==src1==r0 */
  size_t len = init_hdr(buf, pc, pc + 4u, 2u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_SAR, 8u, 17u, 1u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 4u);
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_AND, 8u, 0u, 0u, 17u, 0u, 0u, 0u);
  seed_frame(frame, pc, 0xff000000000000ffULL, 0x8000000000000000ULL, 0xa0u, 0x11u, 0x10u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == 0xf800000000000000ULL && nzcv_byte(frame) == 0xa0u);

  /* XORSHIFT w=4, ROR 8 (zero-extends) */
  len = init_hdr(buf, pc, pc + 4u, 2u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROR, 4u, 17u, 1u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 8u);
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_XOR, 4u, 0u, 0u, 17u, 0u, 0u, 0u);
  seed_frame(frame, pc, 0xffffffff000000ffULL, 0xffff000012345678ULL, 0x50u, 0x22u, 0x00u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == 0x00000000781234a9ULL && nzcv_byte(frame) == 0x50u);

  /* XORNSHIFT w=8, LSL 4 */
  len = init_hdr(buf, pc, pc + 4u, 3u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_SHL, 8u, 17u, 1u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 4u);
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_NOT, 8u, 17u, 17u, 0u, 0u, 0u, 0u);
  emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_XOR, 8u, 0u, 0u, 17u, 0u, 0u, 0u);
  seed_frame(frame, pc, 0x1234ULL, 0x00f0ULL, 0xc0u, 0x77u, 0x10u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == (0x1234ULL ^ ~(0x00f0ULL << 4)) && nzcv_byte(frame) == 0xc0u && rd32(frame + SnapshotParity) == 0x77u);

  /* XORNSHIFT w=4, ShiftAmount=0 */
  len = init_hdr(buf, pc, pc + 4u, 2u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_NOT, 4u, 17u, 1u, 0u, 0u, 0u, 0u);
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_XOR, 4u, 0u, 0u, 17u, 0u, 0u, 0u);
  seed_frame(frame, pc, 0xffffffff0f0f0f0fULL, 0xffffffff0f0f0f0fULL, 0x30u, 0x0u, 0x0u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == 0x00000000ffffffffULL && nzcv_byte(frame) == 0x30u);
}

/* Exact mirror of ColdIR2BExport.cpp OP_UMULL & OP_SMULL. */
static void test_mull(void) {
  const uint64_t pc = 0x503000ULL;
  uint8_t frame[SnapshotFrameSize];
  WafexColdIR2BResult res = {0};
  uint8_t buf[256];

  /* UMULL: ignores upper 32 bits of both inputs, preserves flags */
  size_t len = init_hdr(buf, pc, pc + 4u, 3u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_COPY, 4u, 16u, 0u, 0u, 0u, 0u, 0u);
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_COPY, 4u, 17u, 1u, 0u, 0u, 0u, 0u);
  emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_MUL, 8u, 0u, 16u, 17u, 0u, 0u, 0u);
  seed_frame(frame, pc, 0xdeadbeef80000000ULL, 0xcafebabe00000004ULL, 0xf0u, 0x88u, 0x10u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == 0x0000000200000000ULL && nzcv_byte(frame) == 0xf0u && rd32(frame + SnapshotParity) == 0x88u);

  /* SMULL: sign-extends low 32 bits of both inputs (-4 * 5 = -20, INT32_MIN * INT32_MIN = 2^62) */
  len = init_hdr(buf, pc, pc + 4u, 3u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_BFE, 8u, 16u, 0u, 0u,
           (uint8_t)(WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_SIGN_EXTEND), 0u, 32u);
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_BFE, 8u, 17u, 1u, 0u,
           (uint8_t)(WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_SIGN_EXTEND), 0u, 32u);
  emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_MUL, 8u, 0u, 16u, 17u, 0u, 0u, 0u);
  seed_frame(frame, pc, 0x12345678fffffffcULL, 0x8765432100000005ULL, 0x90u, 0x0u, 0x0u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == (uint64_t)(-20LL) && nzcv_byte(frame) == 0x90u);

  seed_frame(frame, pc, 0x0000000080000000ULL, 0x0000000080000000ULL, 0x60u, 0x0u, 0x0u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == 0x4000000000000000ULL && nzcv_byte(frame) == 0x60u);
}

int main(void) {
  test_adczero();
  test_scalar_logical_shift();
  test_mull();
  puts("PASS: H3-w408-missing-x86-ops-test (OP_ADCZERO, OP_ADCZEROWITHFLAGS, OP_ANDSHIFT/XORSHIFT/XORNSHIFT, OP_UMULL/SMULL)");
  return 0;
}
