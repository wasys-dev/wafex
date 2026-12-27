// SPDX-License-Identifier: MIT
// H3 W412: executable tests for SSE2/SSSE3 vector compare/unary/select/elem ColdIR ops:
//   WAFEX_CIR3_OP_VEC_ALU_EXT (70u, fm=7..14):
//     VCMPEQ(7), VCMPGT(8), VCMPGTZ(9), VCMPLTZ(10), VORN(11), VNOT(12), VNEG(13), VABS(14)
//   WAFEX_CIR3_OP_VEC_BSL     (73u): bitwise select (true & mask) | (false & ~mask)
//   WAFEX_CIR3_OP_VEC_ELEM    (74u): VDUP_ELEM(fm=0), VINS_ELEM(fm=1)
// Plus aliasing, INT_MIN wrap, zero-flag-clobber, and strict validator rejections.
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

static void seed_frame(uint8_t *f, uint64_t rip, uint8_t nzcv_b3, uint32_t pf, uint32_t af) {
  memset(f, 0, SnapshotFrameSize);
  wr64(f + SnapshotRip, rip);
  f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = nzcv_b3;
  wr32(f + SnapshotParity, pf);
  wr32(f + SnapshotAux, af);
}

static void set_xmm(uint8_t *f, unsigned idx, const uint8_t b[16]) {
  memcpy(f + SnapshotXmm + (size_t)idx * 16u, b, 16u);
}

static void get_xmm(const uint8_t *f, unsigned idx, uint8_t b[16]) {
  memcpy(b, f + SnapshotXmm + (size_t)idx * 16u, 16u);
}

static uint64_t wmask(uint8_t w) {
  return (w == 1u) ? 0xffULL : (w == 2u) ? 0xffffULL : (w == 4u) ? 0xffffffffULL : ~0ULL;
}

static int64_t sext(uint64_t v, uint8_t w) {
  if (w == 1u) return (int64_t)(int8_t)(v & 0xffu);
  if (w == 2u) return (int64_t)(int16_t)(v & 0xffffu);
  if (w == 4u) return (int64_t)(int32_t)(v & 0xffffffffu);
  return (int64_t)v;
}

static uint64_t load_lane(const uint8_t b[16], uint8_t w, unsigned i) {
  uint64_t v = 0;
  memcpy(&v, b + i * w, w);
  return v & wmask(w);
}

static void check_flags_preserved(const uint8_t *f, uint8_t nzcv, uint32_t pf, uint32_t af) {
  assert(f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == nzcv);
  assert(rd32(f + SnapshotParity) == pf);
  assert(rd32(f + SnapshotAux) == af);
}

static void test_cmp_and_unary_matrix(void) {
  const uint64_t pc = 0x901000ULL;
  const uint8_t nzcv = 0xb0u;
  const uint32_t pf = 0x55u, af = 0x10u;
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};
  const uint8_t a[16] = {0x00, 0x7f, 0x80, 0xff, 0x01, 0xfe, 0x40, 0xc0,
                         0x00, 0x00, 0x00, 0x80, 0x7e, 0x81, 0x00, 0xff};
  const uint8_t b[16] = {0x00, 0x80, 0x7f, 0xff, 0xfe, 0x01, 0xc0, 0x40,
                         0x00, 0x00, 0x00, 0x00, 0x81, 0x7e, 0x80, 0x7f};

  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const unsigned n = 16u / w;
    const uint64_t m = wmask(w);

    /* VCMPEQ(7), VCMPGT(8), VCMPGTZ(9), VCMPLTZ(10), VNEG(13), VABS(14) */
    const uint8_t fms[6] = {7u, 8u, 9u, 10u, 13u, 14u};
    for (unsigned fi = 0; fi < 6u; ++fi) {
      const uint8_t fm = fms[fi];
      const int two_src = (fm == 7u || fm == 8u);
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 0, a);
      set_xmm(f, 1, b);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 0u /* alias */, 0u, two_src ? 1u : 0u, fm, 0u, 0u);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 0, got);
      for (unsigned i = 0; i < n; ++i) {
        const uint64_t ua = load_lane(a, w, i), ub = load_lane(b, w, i);
        const int64_t sa = sext(ua, w), sb = sext(ub, w);
        uint64_t exp = 0;
        if (fm == 7u) exp = (ua == ub) ? m : 0ULL;
        else if (fm == 8u) exp = (sa > sb) ? m : 0ULL;
        else if (fm == 9u) exp = (sa > 0) ? m : 0ULL;
        else if (fm == 10u) exp = (sa < 0) ? m : 0ULL;
        else if (fm == 13u) exp = (0ULL - ua) & m;
        else exp = (sa < 0) ? ((0ULL - ua) & m) : ua; /* INT_MIN wraps to INT_MIN */
        assert(load_lane(got, w, i) == exp);
      }
      check_flags_preserved(f, nzcv, pf, af);
    }
  }

  /* VORN(11): Vector1 | ~Vector2 (VectorOps.cpp:469-472) */
  {
    uint8_t f[SnapshotFrameSize], buf[128], got[16];
    seed_frame(f, pc, nzcv, pf, af);
    set_xmm(f, 0, a);
    set_xmm(f, 1, b);
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 2u, 0u, 1u, 11u, 0u, 0u);
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    get_xmm(f, 2, got);
    for (unsigned i = 0; i < 16u; ++i) assert(got[i] == (uint8_t)(a[i] | (uint8_t)~b[i]));
    check_flags_preserved(f, nzcv, pf, af);
  }

  /* VNOT(12): ~Vector */
  {
    uint8_t f[SnapshotFrameSize], buf[128], got[16];
    seed_frame(f, pc, nzcv, pf, af);
    set_xmm(f, 3, a);
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 3u, 3u, 0u, 12u, 0u, 0u);
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    get_xmm(f, 3, got);
    for (unsigned i = 0; i < 16u; ++i) assert(got[i] == (uint8_t)~a[i]);
    check_flags_preserved(f, nzcv, pf, af);
  }
}

static void test_bsl_and_elem_ops(void) {
  const uint64_t pc = 0x902000ULL;
  const uint8_t nzcv = 0x90u;
  const uint32_t pf = 0x12u, af = 0x00u;
  const uint8_t t[16] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                         0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
  const uint8_t fl[16] = {0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
                          0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf};
  const uint8_t mk[16] = {0xff, 0x00, 0x0f, 0xf0, 0xaa, 0x55, 0x80, 0x7f,
                          0x01, 0xfe, 0x33, 0xcc, 0x00, 0xff, 0x5a, 0xa5};

  /* VBSL (73u): (true & mask) | (false & ~mask), aliasing dst == mask */
  {
    uint8_t f[SnapshotFrameSize], buf[128], got[16];
    seed_frame(f, pc, nzcv, pf, af);
    set_xmm(f, 0, t);
    set_xmm(f, 1, fl);
    set_xmm(f, 2, mk);
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_BSL, 16u, 2u, 0u, 1u, 0u, 2u, 0u);
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    get_xmm(f, 2, got);
    for (unsigned i = 0; i < 16u; ++i) assert(got[i] == (uint8_t)((t[i] & mk[i]) | (fl[i] & (uint8_t)~mk[i])));
    check_flags_preserved(f, nzcv, pf, af);
  }

  /* VDUP_ELEM (74u, fm=0) & VINS_ELEM (74u, fm=1) across w=1|2|4|8 */
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};
  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const unsigned n = 16u / w;
    const unsigned sidx = n - 1u;
    const unsigned didx = (n > 2u) ? 2u : 0u;

    /* VDUP_ELEM */
    {
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 0, t);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ELEM, w, 0u /* alias */, 0u, 0u, 0u, 0u, sidx);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 0, got);
      const uint64_t exp = load_lane(t, w, sidx);
      for (unsigned i = 0; i < n; ++i) assert(load_lane(got, w, i) == exp);
      check_flags_preserved(f, nzcv, pf, af);
    }

    /* VINS_ELEM (dst == src == 0, src2 == 1) */
    {
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 0, t);
      set_xmm(f, 1, fl);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ELEM, w, 0u, 0u, 1u, 1u, (uint16_t)sidx, didx);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 0, got);
      for (unsigned i = 0; i < n; ++i) {
        const uint64_t exp = (i == didx) ? load_lane(fl, w, sidx) : load_lane(t, w, i);
        assert(load_lane(got, w, i) == exp);
      }
      check_flags_preserved(f, nzcv, pf, af);
    }
  }
}

static void test_strict_rejects(void) {
  const uint64_t pc = 0x903000ULL;
  uint8_t f[SnapshotFrameSize], buf[128];
  seed_frame(f, pc, 0u, 0u, 0u);
  WafexColdIR2BResult res;

  struct Case {
    uint8_t op, w, dst, src, src2, fm;
    uint16_t rsv;
    uint64_t imm;
    uint32_t exp;
  } cases[11] = {
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 1u, 2u, 40u, 0u, 0ULL, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 8u,  0u, 1u, 2u, 11u, 0u, 0ULL, WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 8u,  0u, 1u, 0u, 12u, 0u, 0ULL, WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 1u, 0u, 13u, 0u, 0ULL, WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 4u,  0u, 1u, 2u, 9u,  0u, 0ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_BSL,     8u,  0u, 1u, 2u, 0u,  3u, 0ULL, WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_BSL,     16u, 0u, 1u, 2u, 1u,  3u, 0ULL, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_VEC_BSL,     16u, 0u, 1u, 2u, 0u, 24u, 0ULL, WAFEX_CIR3_ERR_BAD_RESERVED},
    {WAFEX_CIR3_OP_VEC_ELEM,    4u,  0u, 1u, 0u, 2u,  0u, 0ULL, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_VEC_ELEM,    4u,  0u, 1u, 0u, 0u,  1u, 0ULL, WAFEX_CIR3_ERR_BAD_RESERVED},
    {WAFEX_CIR3_OP_VEC_ELEM,    4u,  0u, 1u, 2u, 1u,  4u, 0ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
  };
  for (size_t i = 0; i < 11u; ++i) {
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, cases[i].op, cases[i].w, cases[i].dst, cases[i].src,
             cases[i].src2, cases[i].fm, cases[i].rsv, cases[i].imm);
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 0);
    assert(res.status == cases[i].exp);
  }
}

int main(void) {
  test_cmp_and_unary_matrix();
  test_bsl_and_elem_ops();
  test_strict_rejects();
  puts("PASS: H3-w412-cir-vec-cmp-unary-test (op70/73/74 vcmpeq/gt/gtz/ltz vorn vnot vneg vabs vbsl vdup_elem vins_elem strict_reject=11)");
  return 0;
}
