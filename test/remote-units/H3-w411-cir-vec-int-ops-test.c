// SPDX-License-Identifier: MIT
// H3 W411: executable tests for SSE2/SSSE3 integer vector ColdIR ops:
//   WAFEX_CIR3_OP_VEC_ALU_EXT (70u): VANDN, UMIN, UMAX, SMIN, SMAX, VCMPEQZ, VDUP_GPR
//   WAFEX_CIR3_OP_VEC_SHIFT_I (71u): SHL, LSHR, ASHR immediate (incl. >=wbits clamp/zero)
//   WAFEX_CIR3_OP_VEC_EXTR    (72u): VEXTR / PALIGNR (w=1..8, tail-zeroing, aliasing)
// Plus strict validator rejections and zero-flag-clobber checks.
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

static void test_vandn_and_vdup_and_vcmpeqz(void) {
  const uint64_t pc = 0x801000ULL;
  const uint8_t nzcv = 0xb0u;
  const uint32_t pf = 0x55u, af = 0x10u;

  /* VANDN: Vector1 & ~Vector2 (matching VectorOps.cpp:435) */
  {
    const uint8_t v1[16] = {0xff, 0x0f, 0xf0, 0x00, 0xaa, 0x55, 0x12, 0x34,
                            0x80, 0x7f, 0xde, 0xad, 0xbe, 0xef, 0x01, 0xfe};
    const uint8_t v2[16] = {0x0f, 0x0f, 0x0f, 0xff, 0x55, 0x55, 0x02, 0xf0,
                            0x80, 0x00, 0xce, 0x0d, 0x1e, 0xe0, 0x00, 0xff};
    uint8_t f[SnapshotFrameSize], buf[128], got[16];
    seed_frame(f, pc, nzcv, pf, af);
    set_xmm(f, 0, v1);
    set_xmm(f, 1, v2);
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u /* alias */, 0u, 1u, 0u, 0u, 0u);
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    get_xmm(f, 0, got);
    for (unsigned i = 0; i < 16u; ++i) assert(got[i] == (uint8_t)(v1[i] & (uint8_t)~v2[i]));
    check_flags_preserved(f, nzcv, pf, af);
  }

  /* VCMPEQZ across w=1|2|4|8 */
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};
  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const unsigned n = 16u / w;
    uint8_t src[16], got[16];
    memset(src, 0, sizeof(src));
    for (unsigned i = 0; i < n; ++i) store_lane(src, w, i, (i % 2u == 0u) ? 0ULL : (0x80ULL + i));
    uint8_t f[SnapshotFrameSize], buf[128];
    seed_frame(f, pc, nzcv, pf, af);
    set_xmm(f, 2, src);
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 3u, 2u, 0u, 5u, 0u, 0u);
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    get_xmm(f, 3, got);
    for (unsigned i = 0; i < n; ++i) {
      assert(load_lane(got, w, i) == ((load_lane(src, w, i) == 0ULL) ? wmask(w) : 0ULL));
    }
    check_flags_preserved(f, nzcv, pf, af);
  }

  /* VDUP_GPR across w=1|2|4|8 */
  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const unsigned n = 16u / w;
    const uint64_t gval = 0x1122334455667788ULL;
    uint8_t f[SnapshotFrameSize], buf[128], got[16];
    seed_frame(f, pc, nzcv, pf, af);
    wr64(f + SnapshotGpr, gval);
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 4u, 0u, 0u, 6u, 0u, 0u);
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    get_xmm(f, 4, got);
    for (unsigned i = 0; i < n; ++i) assert(load_lane(got, w, i) == (gval & wmask(w)));
    check_flags_preserved(f, nzcv, pf, af);
  }
}

static void test_minmax_and_shifts_and_extr(void) {
  const uint64_t pc = 0x802000ULL;
  const uint8_t nzcv = 0x90u;
  const uint32_t pf = 0x12u, af = 0x00u;
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};
  const uint8_t a[16] = {0x00, 0x7f, 0x80, 0xff, 0x01, 0xfe, 0x40, 0xc0,
                         0x05, 0xf5, 0x11, 0xee, 0x7e, 0x81, 0x00, 0xff};
  const uint8_t b[16] = {0x01, 0x80, 0x7f, 0x00, 0xfe, 0x01, 0xc0, 0x40,
                         0xf5, 0x05, 0xee, 0x11, 0x81, 0x7e, 0x80, 0x7f};

  /* UMIN/UMAX/SMIN/SMAX across w=1|2|4|8 */
  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const unsigned n = 16u / w;
    for (uint8_t fm = 1u; fm <= 4u; ++fm) {
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 0, a);
      set_xmm(f, 1, b);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 2u, 0u, 1u, fm, 0u, 0u);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 2, got);
      for (unsigned i = 0; i < n; ++i) {
        uint64_t ua = load_lane(a, w, i), ub = load_lane(b, w, i), exp = 0;
        if (fm == 1u) exp = (ua < ub) ? ua : ub;
        else if (fm == 2u) exp = (ua > ub) ? ua : ub;
        else if (fm == 3u) exp = (sext(ua, w) < sext(ub, w)) ? ua : ub;
        else exp = (sext(ua, w) > sext(ub, w)) ? ua : ub;
        assert(load_lane(got, w, i) == exp);
      }
      check_flags_preserved(f, nzcv, pf, af);
    }
  }

  /* VSHLI / VUSHRI / VSSHRI across w=1|2|4|8 and shifts {0, 1, wbits-1, wbits+5} */
  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const uint32_t wbits = (uint32_t)w * 8u;
    const unsigned n = 16u / w;
    const uint64_t shifts[4] = {0u, 1u, wbits - 1u, wbits + 5u};
    for (uint8_t kind = 0u; kind < 3u; ++kind) {
      for (unsigned si = 0; si < 4u; ++si) {
        const uint64_t sh = shifts[si];
        uint8_t f[SnapshotFrameSize], buf[128], got[16];
        seed_frame(f, pc, nzcv, pf, af);
        set_xmm(f, 0, a);
        size_t len = init_hdr(buf, pc, pc + 4u, 1u);
        emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_SHIFT_I, w, 0u, 0u, 0u, kind, 0u, sh);
        WafexColdIR2BResult res;
        assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
        get_xmm(f, 0, got);
        for (unsigned i = 0; i < n; ++i) {
          uint64_t ua = load_lane(a, w, i), exp = 0;
          if (kind == 0u) exp = (sh >= wbits) ? 0ULL : ((ua << sh) & wmask(w));
          else if (kind == 1u) exp = (sh >= wbits) ? 0ULL : (ua >> sh);
          else {
            uint64_t csh = (sh >= wbits) ? (wbits - 1u) : sh;
            exp = (uint64_t)(sext(ua, w) >> csh) & wmask(w);
          }
          assert(load_lane(got, w, i) == exp);
        }
        check_flags_preserved(f, nzcv, pf, af);
      }
    }
  }

  /* VEXTR / PALIGNR: w=1 with index {0,5,16,20,31}, plus w=4 with index 2, aliasing dst==src */
  {
    const unsigned idxs[5] = {0u, 5u, 16u, 20u, 31u};
    uint8_t cat[32];
    memcpy(cat, a, 16);
    memcpy(cat + 16, b, 16);
    for (unsigned ii = 0; ii < 5u; ++ii) {
      const unsigned idx = idxs[ii];
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 0, a);
      set_xmm(f, 1, b);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_EXTR, 1u, 0u, 0u, 1u, 0u, 0u, idx);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 0, got);
      for (unsigned k = 0; k < 16u; ++k) assert(got[k] == ((idx + k < 32u) ? cat[idx + k] : 0u));
      check_flags_preserved(f, nzcv, pf, af);
    }
    uint8_t f[SnapshotFrameSize], buf[128], got[16];
    seed_frame(f, pc, nzcv, pf, af);
    set_xmm(f, 0, a);
    set_xmm(f, 1, b);
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_EXTR, 4u, 2u, 0u, 1u, 0u, 0u, 2u);
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    get_xmm(f, 2, got);
    for (unsigned k = 0; k < 16u; ++k) assert(got[k] == cat[8u + k]);
  }
}

static void test_strict_rejects(void) {
  const uint64_t pc = 0x803000ULL;
  uint8_t f[SnapshotFrameSize], buf[128];
  seed_frame(f, pc, 0u, 0u, 0u);
  WafexColdIR2BResult res;

  struct Case {
    uint8_t op, w, dst, src, src2, fm;
    uint16_t rsv;
    uint64_t imm;
    uint32_t exp;
  } cases[11] = {
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 8u,  0u, 1u, 2u, 0u, 0u, 0ULL, WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 1u, 2u, 1u, 0u, 0ULL, WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 1u, 2u, 95u, 0u, 0ULL, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 4u,  0u, 1u, 2u, 5u, 0u, 0ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 4u,  0u, 20u, 0u, 6u, 0u, 0ULL, WAFEX_CIR3_ERR_UNDEF_TEMP},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 24u, 1u, 2u, 0u, 0u, 0ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 3u,  0u, 1u, 0u, 0u, 0u, 1ULL, WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 4u,  0u, 1u, 0u, 12u, 0u, 1ULL, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 4u,  0u, 1u, 0u, 0u, 0u, 256ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_EXTR,    1u,  0u, 1u, 2u, 0u, 0u, 32ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_EXTR,    4u,  0u, 1u, 2u, 0u, 0u, 4ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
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
  test_vandn_and_vdup_and_vcmpeqz();
  test_minmax_and_shifts_and_extr();
  test_strict_rejects();
  puts("PASS: H3-w411-cir-vec-int-ops-test (op70/71/72 vandn umin/umax/smin/smax vcmpeqz vdup vshli/vushri/vsshri vextr strict_reject=11)");
  return 0;
}
