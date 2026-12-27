// SPDX-License-Identifier: MIT
// H3 W414: executable tests for VecAluExt (70u) fm=27..39:
//   fm=27..28: PSHUFB (mask 0x8f), VTBL1 (oob>=16 -> 0)
//   fm=29..31: VUSHLSWIDE, VUSHRSWIDE, VSSHRSWIDE (64-bit count from vec_lo[src2])
//   fm=32..34: VSQXTNPAIR, VSQXTUNPAIR, VUQXTNPAIR (w=1|2|4 narrowing saturation)
//   fm=35..36: VSMULH, VUMULH (w=1|2|4 high multiply)
//   fm=37:     VURAVG (w=1|2 unsigned rounding average)
//   fm=38..39: VREV32 (w=1|2), VREV64 (w=1|2|4)
// Plus aliasing, zero-flag-clobber, and strict validator rejections.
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

static void store_lane(uint8_t b[16], uint8_t w, unsigned i, uint64_t v) {
  uint64_t m = v & wmask(w);
  memcpy(b + i * w, &m, w);
}

static void check_flags_preserved(const uint8_t *f, uint8_t nzcv, uint32_t pf, uint32_t af) {
  assert(f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == nzcv);
  assert(rd32(f + SnapshotParity) == pf);
  assert(rd32(f + SnapshotAux) == af);
}

static void test_pshufb_vtbl1_and_rev(void) {
  const uint64_t pc = 0xb01000ULL;
  const uint8_t nzcv = 0xb0u;
  const uint32_t pf = 0x55u, af = 0x10u;
  uint8_t tbl[16], idx[16];
  for (unsigned i = 0; i < 16u; ++i) tbl[i] = (uint8_t)(0x10u + i);
  const uint8_t idxs[16] = {0, 15, 0x10, 0x12, 0x80, 0xff, 7, 3, 12, 0x81, 8, 14, 2, 5, 10, 0x90};
  memcpy(idx, idxs, 16);

  /* PSHUFB (27) vs VTBL1 (28) */
  for (uint8_t fm = 27u; fm <= 28u; ++fm) {
    uint8_t f[SnapshotFrameSize], buf[128], got[16];
    seed_frame(f, pc, nzcv, pf, af);
    set_xmm(f, 0, tbl);
    set_xmm(f, 1, idx);
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u /* alias */, 0u, 1u, fm, 0u, 0u);
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    get_xmm(f, 0, got);
    for (unsigned i = 0; i < 16u; ++i) {
      uint8_t exp = (fm == 27u) ? ((idx[i] & 0x80u) ? 0u : tbl[idx[i] & 0x0fu])
                                : ((idx[i] < 16u) ? tbl[idx[i]] : 0u);
      assert(got[i] == exp);
    }
    check_flags_preserved(f, nzcv, pf, af);
  }

  /* VREV32 (38, w=1|2) & VREV64 (39, w=1|2|4) */
  for (uint8_t fm = 38u; fm <= 39u; ++fm) {
    const uint32_t grp = (fm == 38u) ? 4u : 8u;
    for (uint8_t w = 1u; w < grp; w = (uint8_t)(w * 2u)) {
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 2, tbl);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 2u, 2u, 0u, fm, 0u, 0u);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 2, got);
      const unsigned epg = grp / w;
      for (unsigned g = 0; g < 16u / grp; ++g) {
        for (unsigned e = 0; e < epg; ++e) {
          assert(load_lane(got + g * grp, w, e) == load_lane(tbl + g * grp, w, epg - 1u - e));
        }
      }
      check_flags_preserved(f, nzcv, pf, af);
    }
  }
}

static void test_wide_shift_narrow_mulh_avg(void) {
  const uint64_t pc = 0xb02000ULL;
  const uint8_t nzcv = 0x90u;
  const uint32_t pf = 0x12u, af = 0x00u;
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};
  const uint8_t a[16] = {0x00, 0x7f, 0x80, 0xff, 0x01, 0xfe, 0x40, 0xc0,
                         0x05, 0xf5, 0x11, 0xee, 0x7e, 0x81, 0x00, 0xff};
  const uint8_t b[16] = {0x01, 0x80, 0x7f, 0x00, 0xfe, 0x01, 0xc0, 0x40,
                         0xf5, 0x05, 0xee, 0x11, 0x81, 0x7e, 0x80, 0x7f};

  /* Scalar-count wide shifts (29..31) with 64-bit count incl. >UINT32_MAX */
  const uint64_t counts[4] = {0ULL, 3ULL, 64ULL, 0x100000001ULL};
  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const uint32_t wbits = (uint32_t)w * 8u;
    const unsigned n = 16u / w;
    const uint64_t m = wmask(w);
    for (uint8_t fm = 29u; fm <= 31u; ++fm) {
      for (unsigned ci = 0; ci < 4u; ++ci) {
        uint8_t cnt_vec[16];
        memset(cnt_vec, 0, sizeof(cnt_vec));
        wr64(cnt_vec, counts[ci]);
        wr64(cnt_vec + 8, 99ULL); /* upper qword must be ignored */
        uint8_t f[SnapshotFrameSize], buf[128], got[16];
        seed_frame(f, pc, nzcv, pf, af);
        set_xmm(f, 0, a);
        set_xmm(f, 1, cnt_vec);
        size_t len = init_hdr(buf, pc, pc + 4u, 1u);
        emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 0u, 0u, 1u, fm, 0u, 0u);
        WafexColdIR2BResult res;
        assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
        get_xmm(f, 0, got);
        for (unsigned i = 0; i < n; ++i) {
          uint64_t ua = load_lane(a, w, i), exp = 0;
          if (fm == 29u) exp = (counts[ci] >= wbits) ? 0ULL : ((ua << counts[ci]) & m);
          else if (fm == 30u) exp = (counts[ci] >= wbits) ? 0ULL : (ua >> counts[ci]);
          else {
            uint64_t c = (counts[ci] >= wbits - 1u) ? (wbits - 1u) : counts[ci];
            exp = (uint64_t)(sext(ua, w) >> c) & m;
          }
          assert(load_lane(got, w, i) == exp);
        }
        check_flags_preserved(f, nzcv, pf, af);
      }
    }
  }

  /* Narrowing packs (32..34) & MulH (35..36) across w=1|2|4 */
  const uint8_t narrow_w[3] = {1u, 2u, 4u};
  for (unsigned wi = 0; wi < 3u; ++wi) {
    const uint8_t w = narrow_w[wi];
    const uint8_t sw = (uint8_t)(w * 2u);
    const uint32_t wbits = (uint32_t)w * 8u;
    const uint64_t m = wmask(w);
    const int64_t smin = (int64_t)(-(1LL << (wbits - 1u)));
    const int64_t smax = (int64_t)((1ULL << (wbits - 1u)) - 1ULL);
    const unsigned n_half = 8u / w;

    for (uint8_t fm = 32u; fm <= 34u; ++fm) {
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 0, a);
      set_xmm(f, 1, b);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 2u, 0u, 1u, fm, 0u, 0u);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 2, got);
      for (unsigned half = 0; half < 2u; ++half) {
        const uint8_t *sp = half ? b : a;
        for (unsigned i = 0; i < n_half; ++i) {
          uint64_t us = load_lane(sp, sw, i);
          int64_t ss = sext(us, sw);
          uint64_t exp = 0;
          if (fm == 32u) exp = (uint64_t)(ss < smin ? smin : ss > smax ? smax : ss) & m;
          else if (fm == 33u) exp = (ss < 0) ? 0ULL : ((uint64_t)ss > m ? m : (uint64_t)ss);
          else exp = (us > m) ? m : us;
          assert(load_lane(got, w, half * n_half + i) == exp);
        }
      }
      check_flags_preserved(f, nzcv, pf, af);
    }

    for (uint8_t fm = 35u; fm <= 36u; ++fm) {
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 0, a);
      set_xmm(f, 1, b);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 2u, 0u, 1u, fm, 0u, 0u);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 2, got);
      for (unsigned i = 0; i < 16u / w; ++i) {
        uint64_t ua = load_lane(a, w, i), ub = load_lane(b, w, i);
        uint64_t exp = (fm == 35u)
            ? ((uint64_t)(sext(ua, w) * sext(ub, w)) >> wbits) & m
            : ((ua * ub) >> wbits) & m;
        assert(load_lane(got, w, i) == exp);
      }
      check_flags_preserved(f, nzcv, pf, af);
    }
  }

  /* VURAVG (37) across w=1|2 */
  for (unsigned wi = 0; wi < 2u; ++wi) {
    const uint8_t w = widths[wi];
    uint8_t f[SnapshotFrameSize], buf[128], got[16];
    seed_frame(f, pc, nzcv, pf, af);
    set_xmm(f, 0, a);
    set_xmm(f, 1, b);
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 2u, 0u, 1u, 37u, 0u, 0u);
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    get_xmm(f, 2, got);
    for (unsigned i = 0; i < 16u / w; ++i) {
      assert(load_lane(got, w, i) == ((load_lane(a, w, i) + load_lane(b, w, i) + 1ULL) >> 1));
    }
    check_flags_preserved(f, nzcv, pf, af);
  }
}

static void test_strict_rejects(void) {
  const uint64_t pc = 0xb03000ULL;
  uint8_t f[SnapshotFrameSize], buf[128];
  seed_frame(f, pc, 0u, 0u, 0u);
  WafexColdIR2BResult res;
  struct Case {
    uint8_t w, dst, src, src2, fm;
    uint32_t exp;
  } cases[9] = {
    {4u,  0u, 1u, 2u, 92u, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {8u,  0u, 1u, 2u, 27u, WAFEX_CIR3_ERR_BAD_WIDTH},
    {8u,  0u, 1u, 2u, 28u, WAFEX_CIR3_ERR_BAD_WIDTH},
    {8u,  0u, 1u, 2u, 32u, WAFEX_CIR3_ERR_BAD_WIDTH},
    {8u,  0u, 1u, 2u, 35u, WAFEX_CIR3_ERR_BAD_WIDTH},
    {4u,  0u, 1u, 2u, 37u, WAFEX_CIR3_ERR_BAD_WIDTH},
    {4u,  0u, 1u, 0u, 38u, WAFEX_CIR3_ERR_BAD_WIDTH},
    {8u,  0u, 1u, 0u, 39u, WAFEX_CIR3_ERR_BAD_WIDTH},
    {2u,  0u, 1u, 2u, 38u, WAFEX_CIR3_ERR_BAD_OPERAND},
  };
  for (size_t i = 0; i < 9u; ++i) {
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, cases[i].w, cases[i].dst,
             cases[i].src, cases[i].src2, cases[i].fm, 0u, 0ULL);
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 0);
    assert(res.status == cases[i].exp);
  }
}

int main(void) {
  test_pshufb_vtbl1_and_rev();
  test_wide_shift_narrow_mulh_avg();
  test_strict_rejects();
  puts("PASS: H3-w414-cir-vec-shuf-pack-mulh-test (op70 fm=27..39 pshufb vtbl1 wideshift narrowpair mulh avg rev strict_reject=9)");
  return 0;
}
