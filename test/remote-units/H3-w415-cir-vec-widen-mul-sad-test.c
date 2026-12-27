// SPDX-License-Identifier: MIT
// H3 W415: executable tests for VecAluExt (70u) fm=40..57:
//   fm=40..43: VSXTL, VSXTL2, VUXTL, VUXTL2 (w=2|4|8 result lane)
//   fm=44..47: VSMULL, VSMULL2, VUMULL, VUMULL2 (w=2|4|8 result lane)
//   fm=48..49: VUABDL, VUABDL2 (w=2|4|8 result lane)
//   fm=50..52: VSADDLP(w=2|4|8), VSADALP(w=2|4|8), VUADALP(w=8)
//   fm=53:     VUCMPGT (w=1|2|4|8)
//   fm=54..57: VADDV/VUMINV/VUMAXV(w=1|2|4|8), VPOPCOUNT(w=1)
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

static void check_flags_preserved(const uint8_t *f, uint8_t nzcv, uint32_t pf, uint32_t af) {
  assert(f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == nzcv);
  assert(rd32(f + SnapshotParity) == pf);
  assert(rd32(f + SnapshotAux) == af);
}

static unsigned popcount8(uint8_t v) {
  unsigned c = 0u;
  while (v) { c += (v & 1u); v >>= 1; }
  return c;
}

static void test_widen_mul_sad_pairwise(void) {
  const uint64_t pc = 0xc01000ULL;
  const uint8_t nzcv = 0xb0u;
  const uint32_t pf = 0x55u, af = 0x10u;
  const uint8_t a[16] = {0x00, 0x7f, 0x80, 0xff, 0x01, 0xfe, 0x40, 0xc0,
                         0x05, 0xf5, 0x11, 0xee, 0x7e, 0x81, 0x00, 0xff};
  const uint8_t b[16] = {0x01, 0x80, 0x7f, 0x00, 0xfe, 0x01, 0xc0, 0x40,
                         0xf5, 0x05, 0xee, 0x11, 0x81, 0x7e, 0x80, 0x7f};
  const uint8_t rw[3] = {2u, 4u, 8u};

  for (unsigned wi = 0; wi < 3u; ++wi) {
    const uint8_t w = rw[wi];
    const uint8_t sw = (uint8_t)(w / 2u);
    const unsigned n = 16u / w;
    const uint64_t m = wmask(w);

    /* VSXTL(40), VSXTL2(41), VUXTL(42), VUXTL2(43) */
    for (uint8_t fm = 40u; fm <= 43u; ++fm) {
      const unsigned base = (fm == 41u || fm == 43u) ? n : 0u;
      const int is_s = (fm <= 41u);
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 0, a);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 0u /* alias */, 0u, 0u, fm, 0u, 0u);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 0, got);
      for (unsigned i = 0; i < n; ++i) {
        uint64_t us = load_lane(a, sw, base + i);
        uint64_t exp = is_s ? ((uint64_t)sext(us, sw) & m) : us;
        assert(load_lane(got, w, i) == exp);
      }
      check_flags_preserved(f, nzcv, pf, af);
    }

    /* VSMULL(44), VSMULL2(45), VUMULL(46), VUMULL2(47), VUABDL(48), VUABDL2(49) */
    for (uint8_t fm = 44u; fm <= 49u; ++fm) {
      const unsigned base = (fm == 45u || fm == 47u || fm == 49u) ? n : 0u;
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
        uint64_t ua = load_lane(a, sw, base + i), ub = load_lane(b, sw, base + i);
        uint64_t exp = 0;
        if (fm == 44u || fm == 45u) exp = (uint64_t)(sext(ua, sw) * sext(ub, sw)) & m;
        else if (fm == 46u || fm == 47u) exp = (ua * ub) & m;
        else exp = (ua >= ub) ? (ua - ub) : (ub - ua);
        assert(load_lane(got, w, i) == exp);
      }
      check_flags_preserved(f, nzcv, pf, af);
    }

    /* VSADDLP(50), VSADALP(51), VUADALP(52, w=8) */
    for (uint8_t fm = 50u; fm <= 52u; ++fm) {
      if (fm == 52u && w != 8u) continue;
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 0, a);
      set_xmm(f, 1, b);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 2u, 0u, (fm == 50u) ? 0u : 1u, fm, 0u, 0u);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 2, got);
      for (unsigned i = 0; i < n; ++i) {
        uint64_t u0 = load_lane(a, sw, 2u * i), u1 = load_lane(a, sw, 2u * i + 1u);
        uint64_t acc = (fm == 50u) ? 0ULL : load_lane(b, w, i);
        uint64_t exp = (fm == 52u)
            ? (u0 + u1 + acc) & m
            : ((uint64_t)(sext(u0, sw) + sext(u1, sw)) + acc) & m;
        assert(load_lane(got, w, i) == exp);
      }
      check_flags_preserved(f, nzcv, pf, af);
    }
  }
}

static void test_ucmpgt_and_reductions(void) {
  const uint64_t pc = 0xc02000ULL;
  const uint8_t nzcv = 0x90u;
  const uint32_t pf = 0x12u, af = 0x00u;
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};
  const uint8_t a[16] = {0x00, 0x7f, 0x80, 0xff, 0x01, 0xfe, 0x40, 0xc0,
                         0x05, 0xf5, 0x11, 0xee, 0x7e, 0x81, 0x00, 0xff};
  const uint8_t b[16] = {0x01, 0x80, 0x7f, 0x00, 0xfe, 0x01, 0xc0, 0x40,
                         0xf5, 0x05, 0xee, 0x11, 0x81, 0x7e, 0x80, 0x7f};

  for (unsigned wi = 0; wi < 4u; ++wi) {
    const uint8_t w = widths[wi];
    const unsigned n = 16u / w;
    const uint64_t m = wmask(w);

    /* VUCMPGT (53) */
    {
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 0, a); set_xmm(f, 1, b);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 2u, 0u, 1u, 53u, 0u, 0u);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 2, got);
      for (unsigned i = 0; i < n; ++i) {
        assert(load_lane(got, w, i) == ((load_lane(a, w, i) > load_lane(b, w, i)) ? m : 0ULL));
      }
      check_flags_preserved(f, nzcv, pf, af);
    }

    /* VADDV(54), VUMINV(55), VUMAXV(56) */
    for (uint8_t fm = 54u; fm <= 56u; ++fm) {
      uint8_t f[SnapshotFrameSize], buf[128], got[16];
      seed_frame(f, pc, nzcv, pf, af);
      set_xmm(f, 0, a);
      size_t len = init_hdr(buf, pc, pc + 4u, 1u);
      emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 0u /* alias */, 0u, 0u, fm, 0u, 0u);
      WafexColdIR2BResult res;
      assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      get_xmm(f, 0, got);
      uint64_t acc = load_lane(a, w, 0u);
      for (unsigned i = 1u; i < n; ++i) {
        uint64_t v = load_lane(a, w, i);
        if (fm == 54u) acc = (acc + v) & m;
        else if (fm == 55u) { if (v < acc) acc = v; }
        else { if (v > acc) acc = v; }
      }
      assert(load_lane(got, w, 0u) == acc);
      for (unsigned i = 1u; i < n; ++i) assert(load_lane(got, w, i) == 0ULL);
      check_flags_preserved(f, nzcv, pf, af);
    }
  }

  /* VPOPCOUNT (57, w=1) */
  {
    uint8_t f[SnapshotFrameSize], buf[128], got[16];
    seed_frame(f, pc, nzcv, pf, af);
    set_xmm(f, 3, a);
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 1u, 3u, 3u, 0u, 57u, 0u, 0u);
    WafexColdIR2BResult res;
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    get_xmm(f, 3, got);
    for (unsigned i = 0; i < 16u; ++i) assert(got[i] == popcount8(a[i]));
    check_flags_preserved(f, nzcv, pf, af);
  }
}

static void test_strict_rejects(void) {
  const uint64_t pc = 0xc03000ULL;
  uint8_t f[SnapshotFrameSize], buf[128];
  seed_frame(f, pc, 0u, 0u, 0u);
  WafexColdIR2BResult res;
  struct Case {
    uint8_t w, dst, src, src2, fm;
    uint32_t exp;
  } cases[7] = {
    {4u, 0u, 1u, 2u, 64u, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {1u, 0u, 1u, 0u, 40u, WAFEX_CIR3_ERR_BAD_WIDTH},
    {1u, 0u, 1u, 2u, 44u, WAFEX_CIR3_ERR_BAD_WIDTH},
    {4u, 0u, 1u, 2u, 52u, WAFEX_CIR3_ERR_BAD_WIDTH},
    {2u, 0u, 1u, 0u, 57u, WAFEX_CIR3_ERR_BAD_WIDTH},
    {2u, 0u, 1u, 2u, 40u, WAFEX_CIR3_ERR_BAD_OPERAND},
    {4u, 0u, 1u, 2u, 54u, WAFEX_CIR3_ERR_BAD_OPERAND},
  };
  for (size_t i = 0; i < 7u; ++i) {
    size_t len = init_hdr(buf, pc, pc + 4u, 1u);
    emit_rec(buf, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, cases[i].w, cases[i].dst,
             cases[i].src, cases[i].src2, cases[i].fm, 0u, 0ULL);
    assert(WafexColdIR2BExecute(f, sizeof(f), buf, len, 16u, NULL, &res) == 0);
    assert(res.status == cases[i].exp);
  }
}

int main(void) {
  test_widen_mul_sad_pairwise();
  test_ucmpgt_and_reductions();
  test_strict_rejects();
  puts("PASS: H3-w415-cir-vec-widen-mul-sad-test (op70 fm=40..57 widen wmull uabdl pairwise ucmpgt red popcnt strict_reject=7)");
  return 0;
}
