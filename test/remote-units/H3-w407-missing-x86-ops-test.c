// SPDX-License-Identifier: MIT
// H3 W407: executable CIR3 lowering & exact NZCV/PF/AF equivalence tests for
// OP_TESTZ, OP_ADCNZCV, OP_SBBNZCV, OP_BFXIL, and OP_ORLSHL/ORLSHR/ORNROR.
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
static uint32_t get_c_raw(const uint8_t *f) { return (uint32_t)((nzcv_byte(f) >> 5) & 1u); } // !x86_CF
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

/* Exact mirror of ColdIR2BExport.cpp OP_TESTZ lowering. */
static void test_testz(void) {
  const uint64_t pc = 0x401000ULL;
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};
  const uint64_t vals[4][3][2] = {
    {{0x1200ULL, 0xffULL}, {0x0080ULL, 0x0080ULL}, {0x0055ULL, 0x0001ULL}},
    {{0x12340000ULL, 0xffffULL}, {0x8000ULL, 0x8000ULL}, {0x0001ULL, 0x0003ULL}},
    {{0x100000000ULL, 0xffffffffULL}, {0x80000000ULL, 0x80000000ULL}, {0x1234ULL, 0x1000ULL}},
    {{0x0f0f0f0f0f0f0f0fULL, 0xf0f0f0f0f0f0f0f0ULL}, {0x8000000000000000ULL, 0x8000000000000000ULL}, {0x0001ULL, 0x0001ULL}},
  };
  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const uint8_t tw = (w < 4u) ? 4u : w;
    const uint8_t recs = (w < 4u) ? 5u : 4u;
    uint8_t buf[256];
    const size_t blen = init_hdr(buf, pc, pc + 4u, recs);
    uint32_t k = 0;
    emit_rec(buf, k++, (uint8_t)WAFEX_CIR3_OP_AND, tw, 16u, 0u, 1u, 0u, 0u, 0u);
    if (w < 4u) {
      emit_rec(buf, k++, (uint8_t)WAFEX_CIR3_OP_AND, 4u, 16u, 16u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, wmask(w));
    }
    emit_rec(buf, k++, (uint8_t)WAFEX_CIR3_OP_AND, tw, 0u, 16u, 16u,
             (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_DISCARD_DST), 0u, 0u);
    emit_rec(buf, k++, (uint8_t)WAFEX_CIR3_OP_RMIF_NZCV, 8u, 0u, 0u, 0u, 0x81u, 0u, 0u);
    emit_rec(buf, k++, (uint8_t)WAFEX_CIR3_OP_CARRY_INVERT, 4u, 0u, 0u, 0u, 0u, 0u, 0u);
    for (unsigned ci = 0; ci < 3u; ++ci) {
      const uint64_t a = vals[wi][ci][0], b = vals[wi][ci][1];
      const uint32_t exp_z = (((a & b) & wmask(w)) == 0u) ? 1u : 0u;
      uint8_t frame[SnapshotFrameSize];
      seed_frame(frame, pc, a, b, 0xf0u, 0x5au, 0x10u);
      WafexColdIR2BResult res = {0};
      assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, blen, 4u, NULL, &res) == 1);
      assert(res.status == (uint32_t)WAFEX_CIR3_OK);
      assert(get_n(frame) == 0u && get_z(frame) == exp_z && get_c_raw(frame) == 0u && get_v(frame) == 0u);
      assert(rd64(frame + SnapshotGpr) == a && rd32(frame + SnapshotParity) == 0x5au && rd32(frame + SnapshotAux) == 0x10u);
    }
  }
}

/* Exact mirror of ColdIR2BExport.cpp OP_ADCNZCV & OP_SBBNZCV lowering. */
static void test_adc_sbb_nzcv(void) {
  const uint64_t pc = 0x402000ULL;
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};
  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const uint64_t m = wmask(w);
    const uint64_t sbit = (uint64_t)w * 8u - 1u;
    const uint64_t sign_max = m >> 1;
    const uint64_t cases[5][3] = {
      {0u, 0u, 0u}, {0u, 0u, 1u}, {m, 0u, 1u}, {sign_max, 0u, 1u}, {m, m, 1u},
    };
    /* OP_ADCNZCV: CarryInvert + AdcSbb(ADC|WRITE_NZCV|DISCARD_DST) + CarryInvert */
    uint8_t adc_buf[256];
    const size_t adc_len = init_hdr(adc_buf, pc, pc + 4u, 3u);
    emit_rec(adc_buf, 0u, (uint8_t)WAFEX_CIR3_OP_CARRY_INVERT, 4u, 0u, 0u, 0u, 0u, 0u, 0u);
    emit_rec(adc_buf, 1u, (uint8_t)WAFEX_CIR3_OP_ADC_SBB, w, 0u, 0u, 1u,
             (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_DISCARD_DST), 0u, 0u);
    emit_rec(adc_buf, 2u, (uint8_t)WAFEX_CIR3_OP_CARRY_INVERT, 4u, 0u, 0u, 0u, 0u, 0u, 0u);

    /* OP_SBBNZCV: AdcSbb(SBB|WRITE_NZCV|DISCARD_DST) */
    uint8_t sbb_buf[256];
    const size_t sbb_len = init_hdr(sbb_buf, pc, pc + 4u, 1u);
    emit_rec(sbb_buf, 0u, (uint8_t)WAFEX_CIR3_OP_ADC_SBB, w, 0u, 0u, 1u,
             (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_DISCARD_DST | 0x20u), 0u, 0u);

    for (unsigned ci = 0; ci < 5u; ++ci) {
      const uint64_t a = cases[ci][0], b = cases[ci][1], cin = cases[ci][2];
      /* ADC with raw NZCV.C == cin (FEX OP_ADCNZCV InvertCarryIn=false) */
      {
        uint64_t t = (a + b) & m;
        uint64_t r = (t + cin) & m;
        uint32_t cout = (uint32_t)((t < a) || (r < t));
        uint32_t ov = (uint32_t)((((~(a ^ b)) & (a ^ r)) >> sbit) & 1u);
        uint8_t frame[SnapshotFrameSize];
        seed_frame(frame, pc, a, b, cin ? 0x20u : 0x00u, 0x33u, 0x00u);
        WafexColdIR2BResult res = {0};
        assert(WafexColdIR2BExecute(frame, sizeof(frame), adc_buf, adc_len, 4u, NULL, &res) == 1);
        assert(get_n(frame) == (uint32_t)((r >> sbit) & 1u));
        assert(get_z(frame) == (r == 0u ? 1u : 0u));
        assert(get_c_raw(frame) == cout);
        assert(get_v(frame) == ov);
        assert(rd64(frame + SnapshotGpr) == a && rd32(frame + SnapshotParity) == 0x33u);
      }
      /* SBB with raw NZCV.C == !borrow (FEX OP_SBBNZCV InvertCarryIn=true) */
      {
        uint64_t t = (a - b) & m;
        uint64_t r = (t - cin) & m;
        uint32_t borrow = (uint32_t)((a < b) || (t < cin));
        uint32_t ov = (uint32_t)((((a ^ b) & (a ^ r)) >> sbit) & 1u);
        uint8_t frame[SnapshotFrameSize];
        seed_frame(frame, pc, a, b, cin ? 0x00u : 0x20u, 0x77u, 0x10u);
        WafexColdIR2BResult res = {0};
        assert(WafexColdIR2BExecute(frame, sizeof(frame), sbb_buf, sbb_len, 4u, NULL, &res) == 1);
        assert(get_n(frame) == (uint32_t)((r >> sbit) & 1u));
        assert(get_z(frame) == (r == 0u ? 1u : 0u));
        assert(get_c_raw(frame) == (borrow ^ 1u));
        assert(get_v(frame) == ov);
        assert(rd64(frame + SnapshotGpr) == a && rd32(frame + SnapshotParity) == 0x77u && rd32(frame + SnapshotAux) == 0x10u);
      }
    }
  }
}

/* Exact mirror of ColdIR2BExport.cpp OP_BFXIL lowering (dst==dest alias, w=0, full, general). */
static void test_bfxil(void) {
  const uint64_t pc = 0x403000ULL;
  uint8_t frame[SnapshotFrameSize];
  WafexColdIR2BResult res = {0};
  uint8_t buf[256];

  /* w=8, lsb=12, width=16, dst==dest==r0, src=r1 */
  size_t len = init_hdr(buf, pc, pc + 4u, 2u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_BFE, 8u, 16u, 1u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 16u | (12ULL << 8));
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_BFI, 8u, 0u, 0u, 16u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 16u);
  seed_frame(frame, pc, 0x1122334455667788ULL, 0x000000000abcd000ULL, 0xa0u, 0x11u, 0x10u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == 0x112233445566abcdULL);
  assert(nzcv_byte(frame) == 0xa0u && rd32(frame + SnapshotParity) == 0x11u && rd32(frame + SnapshotAux) == 0x10u);

  /* w=4 zero-extension, lsb=8, width=8 */
  len = init_hdr(buf, pc, pc + 4u, 2u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_BFE, 4u, 16u, 1u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 8u | (8ULL << 8));
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_BFI, 4u, 0u, 0u, 16u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 8u);
  seed_frame(frame, pc, 0xdeadbeef123456ffULL, 0x000000000000a500ULL, 0x50u, 0x22u, 0x00u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == 0x00000000123456a5ULL && nzcv_byte(frame) == 0x50u);

  /* w=4, width=0 preserves low 32 bits of dest (zero-extended) */
  len = init_hdr(buf, pc, pc + 4u, 1u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_BFI, 4u, 0u, 0u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 0u);
  seed_frame(frame, pc, 0xffffffff12345678ULL, 0x9999ULL, 0x30u, 0x0u, 0x0u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == 0x0000000012345678ULL && nzcv_byte(frame) == 0x30u);

  /* w=8, full width=64, lsb=0 copies src */
  len = init_hdr(buf, pc, pc + 4u, 1u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_BFI, 8u, 0u, 0u, 1u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 64u);
  seed_frame(frame, pc, 0x1ULL, 0xfedcba9876543210ULL, 0x90u, 0x0u, 0x0u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == 0xfedcba9876543210ULL && nzcv_byte(frame) == 0x90u);
}

/* Exact mirror of ColdIR2BExport.cpp OP_ORLSHL / OP_ORLSHR / OP_ORNROR lowering. */
static void test_fused_or(void) {
  const uint64_t pc = 0x404000ULL;
  uint8_t frame[SnapshotFrameSize];
  WafexColdIR2BResult res = {0};
  uint8_t buf[256];

  /* ORLSHL w=8, sh=7, dst==src1==r0, src2=r1 */
  size_t len = init_hdr(buf, pc, pc + 4u, 2u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_SHL, 8u, 17u, 1u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 7u);
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_OR, 8u, 0u, 0u, 17u, 0u, 0u, 0u);
  seed_frame(frame, pc, 0x1005ULL, 0x0123456789abcdefULL, 0xb0u, 0x44u, 0x10u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == (0x1005ULL | (0x0123456789abcdefULL << 7)));
  assert(nzcv_byte(frame) == 0xb0u && rd32(frame + SnapshotParity) == 0x44u && rd32(frame + SnapshotAux) == 0x10u);

  /* ORLSHR w=4 (zero-extends), sh=31 */
  len = init_hdr(buf, pc, pc + 4u, 2u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_SHR, 4u, 17u, 1u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 31u);
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_OR, 4u, 0u, 0u, 17u, 0u, 0u, 0u);
  seed_frame(frame, pc, 0xffff000000000004ULL, 0xffff000080000000ULL, 0x60u, 0x0u, 0x0u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == 0x0000000000000005ULL && nzcv_byte(frame) == 0x60u);

  /* ORNROR w=8, rot=4, dst==src1==r0, src2=r1 */
  len = init_hdr(buf, pc, pc + 4u, 3u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROR, 8u, 17u, 1u, 0u, (uint8_t)WAFEX_CIR3_FM_IMM_MODE, 0u, 4u);
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_NOT, 8u, 17u, 17u, 0u, 0u, 0u, 0u);
  emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_OR, 8u, 0u, 0u, 17u, 0u, 0u, 0u);
  const uint64_t a = 0x00000000000000f0ULL;
  const uint64_t b = 0x0123456789abcdefULL;
  const uint64_t exp = a | ~((b >> 4) | (b << 60));
  seed_frame(frame, pc, a, b, 0xc0u, 0x99u, 0x10u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == exp && nzcv_byte(frame) == 0xc0u && rd32(frame + SnapshotParity) == 0x99u);

  /* ORNROR w=4, rot=0 */
  len = init_hdr(buf, pc, pc + 4u, 2u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_NOT, 4u, 17u, 1u, 0u, 0u, 0u, 0u);
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_OR, 4u, 0u, 0u, 17u, 0u, 0u, 0u);
  seed_frame(frame, pc, 0xffffffff0000000fULL, 0xffffffff0f0f0f0fULL, 0x10u, 0x0u, 0x0u);
  assert(WafexColdIR2BExecute(frame, sizeof(frame), buf, len, 4u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr) == 0x00000000f0f0f0ffULL && nzcv_byte(frame) == 0x10u);
}

int main(void) {
  test_testz();
  test_adc_sbb_nzcv();
  test_bfxil();
  test_fused_or();
  puts("PASS: H3-w407-missing-x86-ops-test (OP_TESTZ, OP_ADCNZCV, OP_SBBNZCV, OP_BFXIL, OP_ORLSHL/ORLSHR/ORNROR)");
  return 0;
}
