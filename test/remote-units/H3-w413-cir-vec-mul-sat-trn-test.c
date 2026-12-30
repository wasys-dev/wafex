// SPDX-License-Identifier: MIT
// H3 W413: executable tests for VecAluExt (70u) fm=15..26 across w=1|2|4|8:
//   fm=15..18: VUNZIP, VUNZIP2, VTRN, VTRN2 (exact MakeLaneShuffle(16, w, Kind))
//   fm=19:     VMUL (wrapping lane multiply)
//   fm=20..23: VUQADD, VUQSUB, VSQADD, VSQSUB (unsigned/signed saturating add/sub)
//   fm=24..26: VUSHL, VUSHR, VSSHR (RangeCheck=true per-lane variable shift)
// Plus aliasing, INT_MIN/INT_MAX/UINT_MAX saturation edges, zero-flag-clobber,
// and strict validator rejections.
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

static void test_unzip_trn(void) {
  const uint64_t pc = 0xa01000ULL;
  const uint8_t nzcv = 0xb0u;
  const uint32_t pf = 0x55u, af = 0x10u;
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};
  uint8_t a[16], b[16];
  for (unsigned i = 0; i < 16u; ++i) { a[i] = (uint8_t)(0x10u + i); b[i] = (uint8_t)(0x80u + i); }

  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const unsigned n = 16u / w;
    for (uint8_t fm = 15u; fm <= 18u; ++fm) {
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 0, a);
      set_xmm(f, 1, b);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 0u /* alias */, 0u, 1u, fm, 0u, 0u);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 0, got);
      for (unsigned o = 0; o < n; ++o) {
        unsigned src_lane = 0u, from_hi = 0u;
        if (fm == 15u || fm == 16u) {
          from_hi = (o >= n / 2u);
          src_lane = (o % (n / 2u)) * 2u + ((fm == 16u) ? 1u : 0u);
        } else {
          from_hi = (o & 1u);
          src_lane = (o / 2u) * 2u + ((fm == 18u) ? 1u : 0u);
        }
        assert(load_lane(got, w, o) == load_lane(from_hi ? b : a, w, src_lane));
      }
      check_flags_preserved(f, nzcv, pf, af);
    }
  }
}

static void test_mul_sat_varshift(void) {
  const uint64_t pc = 0xa02000ULL;
  const uint8_t nzcv = 0x90u;
  const uint32_t pf = 0x12u, af = 0x00u;
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};

  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const uint32_t wbits = (uint32_t)w * 8u;
    const unsigned n = 16u / w;
    const uint64_t m = wmask(w);
    const uint64_t smin = 1ULL << (wbits - 1u);
    const uint64_t smax = smin - 1ULL;

    uint8_t a[16], b[16], shv[16];
    memset(a, 0, sizeof(a)); memset(b, 0, sizeof(b)); memset(shv, 0, sizeof(shv));
    const uint64_t va[4] = {0ULL, smax, smin, m};
    const uint64_t vb[4] = {smin, 1ULL, 1ULL, 5ULL};
    const uint64_t vs[5] = {0ULL, 1ULL, wbits - 1u, wbits, wbits + 7u};
    for (unsigned i = 0; i < n; ++i) {
      store_lane(a, w, i, va[i % 4u]);
      store_lane(b, w, i, vb[i % 4u]);
      store_lane(shv, w, i, vs[i % 5u]);
    }

    for (uint8_t fm = 19u; fm <= 26u; ++fm) {
      const int is_sh = (fm >= 24u);
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 0, a);
      set_xmm(f, 1, is_sh ? shv : b);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 2u, 0u, 1u, fm, 0u, 0u);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 2, got);
      for (unsigned i = 0; i < n; ++i) {
        const uint64_t ua = load_lane(a, w, i);
        const uint64_t ub = load_lane(is_sh ? shv : b, w, i);
        uint64_t exp = 0;
        if (fm == 19u) {
          exp = (ua * ub) & m;
        } else if (fm == 20u) {
          const uint64_t s = (ua + ub) & m;
          exp = (s < ua) ? m : s;
        } else if (fm == 21u) {
          exp = (ua < ub) ? 0ULL : (ua - ub);
        } else if (fm == 22u) {
          const int64_t sa = sext(ua, w), sb = sext(ub, w);
          const uint64_t s = (ua + ub) & m;
          const int64_t ss = sext(s, w);
          if (sa > 0 && sb > 0 && ss < 0) exp = smax;
          else if (sa < 0 && sb < 0 && ss >= 0) exp = smin;
          else exp = s;
        } else if (fm == 23u) {
          const int64_t sa = sext(ua, w), sb = sext(ub, w);
          const uint64_t d = (ua - ub) & m;
          const int64_t sd = sext(d, w);
          if (sa >= 0 && sb < 0 && sd < 0) exp = smax;
          else if (sa < 0 && sb > 0 && sd >= 0) exp = smin;
          else exp = d;
        } else if (fm == 24u) {
          exp = (ub >= wbits) ? 0ULL : ((ua << ub) & m);
        } else if (fm == 25u) {
          exp = (ub >= wbits) ? 0ULL : (ua >> ub);
        } else {
          const uint64_t c = (ub >= wbits - 1u) ? (wbits - 1u) : ub;
          exp = (uint64_t)(sext(ua, w) >> c) & m;
        }
        assert(load_lane(got, w, i) == exp);
      }
      check_flags_preserved(f, nzcv, pf, af);
    }
  }
}

static void test_strict_rejects(void) {
  const uint64_t pc = 0xa03000ULL;
  uint8_t f[SnapshotFrameSize], buf[128];
  seed_frame(f, pc, 0u, 0u, 0u);
  WafexColdIR2BResult res;
  struct Case {
    uint8_t w, dst, src, src2, fm;
    uint64_t imm;
    uint32_t exp;
  } cases[6] = {
    {4u,  0u, 1u, 2u, 95u, 0ULL, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {16u, 0u, 1u, 2u, 19u, 0ULL, WAFEX_CIR3_ERR_BAD_WIDTH},
    {3u,  0u, 1u, 2u, 20u, 0ULL, WAFEX_CIR3_ERR_BAD_WIDTH},
    {4u,  0u, 1u, 2u, 15u, 1ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
    {4u, 24u, 1u, 2u, 24u, 0ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
    {4u,  0u, 1u, 24u, 26u, 0ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
  };
  for (size_t i = 0; i < 6u; ++i) {
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, cases[i].w, cases[i].dst,
             cases[i].src, cases[i].src2, cases[i].fm, 0u, cases[i].imm);
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 0);
    assert(res.status == cases[i].exp);
  }
}

int main(void) {
  test_unzip_trn();
  test_mul_sat_varshift();
  test_strict_rejects();
  puts("PASS: H3-w413-cir-vec-mul-sat-trn-test (op70 fm=15..26 vunzip/trn vmul vuq/vsq vushl/vushr/vsshr strict_reject=6)");
  return 0;
}
