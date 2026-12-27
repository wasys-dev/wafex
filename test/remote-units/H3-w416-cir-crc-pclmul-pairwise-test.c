// SPDX-License-Identifier: MIT
// H3 W416: executable tests for:
//   WAFEX_CIR3_OP_VEC_ALU_EXT (70u) fm=58..63: VADDP, VSQXTN, PCLMUL(s1,s2)
//   WAFEX_CIR3_OP_VEC_SHIFT_I (71u) fm=3..10:  VUSHRNI/2, VRSHRN/PAIR, VSRSHR, VSQSHL, VSSHLL/2
//   WAFEX_CIR3_OP_CRC32       (75u):           CRC32C w=1|2|4|8 (RFC 3720 verified)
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
  v &= wmask(w);
  if (w == 8u) return (int64_t)v;
  const uint32_t bits = (uint32_t)w * 8u;
  return (v & (1ULL << (bits - 1u))) ? (int64_t)(v | (~0ULL << bits)) : (int64_t)v;
}

static uint64_t rd_lane(const uint8_t b[16], uint32_t idx, uint8_t w) {
  uint64_t v = 0u;
  for (uint32_t k = 0u; k < (uint32_t)w; ++k) v |= ((uint64_t)b[idx * w + k]) << (k * 8u);
  return v;
}

static void wr_lane(uint8_t b[16], uint32_t idx, uint8_t w, uint64_t v) {
  for (uint32_t k = 0u; k < (uint32_t)w; ++k) b[idx * w + k] = (uint8_t)((v >> (k * 8u)) & 0xffu);
}

static void assert_flags_kept(const uint8_t *f, uint8_t nzcv_b3, uint32_t pf, uint32_t af) {
  assert(f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == nzcv_b3);
  assert(rd32(f + SnapshotParity) == pf);
  assert(rd32(f + SnapshotAux) == af);
}

static uint32_t ref_crc32c(uint32_t crc, uint64_t data, uint8_t w) {
  for (uint32_t i = 0u; i < (uint32_t)w; ++i) {
    crc ^= (uint32_t)(data & 0xffULL);
    data >>= 8u;
    for (uint32_t b = 0u; b < 8u; ++b) {
      crc = (crc & 1u) ? ((crc >> 1u) ^ 0x82f63b78u) : (crc >> 1u);
    }
  }
  return crc;
}

int main(void) {
  const uint64_t entry = 0x4000ULL, ft = 0x4010ULL;
  const uint8_t nzcv = 0xb0u;
  const uint32_t pf = 0x5au, af = 0x10u;
  uint8_t rec[WAFEX_CIR3_HEADER_BYTES + WAFEX_CIR3_RECORD_BYTES];
  uint8_t frame[SnapshotFrameSize];
  WafexColdIR2BResult res;
  const uint8_t A[16] = {
    0x00, 0x7f, 0x80, 0xff, 0x01, 0x02, 0xfe, 0x81,
    0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80
  };
  const uint8_t B[16] = {
    0x05, 0x01, 0x80, 0x00, 0xff, 0x7e, 0x01, 0x7f,
    0x82, 0x70, 0x60, 0x50, 0x40, 0x30, 0x20, 0x11
  };
  const uint8_t widths[4] = {1u, 2u, 4u, 8u};

  // 1. WAFEX_CIR3_OP_CRC32 (75u): w=1|2|4|8, aliasing, RFC 3720 "123456789"
  for (int wi = 0; wi < 4; ++wi) {
    const uint8_t w = widths[wi];
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_CRC32, w, 0u, 0u, 2u, 0u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 0u * 8u, 0xdeadbeef12345678ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0x0123456789abcdefULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 0u * 8u) == (uint64_t)ref_crc32c(0x12345678u, 0x0123456789abcdefULL, w));
    assert_flags_kept(frame, nzcv, pf, af);
  }
  {
    // RFC 3720 Castagnoli vector: "123456789" -> 0xe3069283
    const char *msg = "123456789";
    uint32_t crc = 0xffffffffu;
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_CRC32, 1u, 1u, 1u, 2u, 0u, 0u, 0u);
    for (int i = 0; i < 9; ++i) {
      seed_frame(frame, entry, nzcv, pf, af);
      wr64(frame + SnapshotGpr + 1u * 8u, 0xabcd000000000000ULL | (uint64_t)crc);
      wr64(frame + SnapshotGpr + 2u * 8u, (uint64_t)(uint8_t)msg[i]);
      assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      crc = (uint32_t)rd64(frame + SnapshotGpr + 1u * 8u);
      assert((rd64(frame + SnapshotGpr + 1u * 8u) >> 32u) == 0ULL);
    }
    assert((crc ^ 0xffffffffu) == 0xe3069283u);
    // Aliasing: dst == src2
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_CRC32, 4u, 2u, 1u, 2u, 0u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 1u * 8u, 0x11223344ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0x55667788ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert(rd64(frame + SnapshotGpr + 2u * 8u) == (uint64_t)ref_crc32c(0x11223344u, 0x55667788ULL, 4u));
  }

  // 2. op70 fm=58: VADDP (w=1|2|4|8) + aliasing
  for (int wi = 0; wi < 4; ++wi) {
    const uint8_t w = widths[wi];
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 0u, 0u, 1u, 58u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm(frame, 0u, A); set_xmm(frame, 1u, B);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    uint8_t out[16], exp[16];
    get_xmm(frame, 0u, out);
    const uint32_t pairs = 8u / w;
    for (uint32_t i = 0u; i < pairs; ++i) {
      wr_lane(exp, i, w, (rd_lane(A, 2u * i, w) + rd_lane(A, 2u * i + 1u, w)) & wmask(w));
      wr_lane(exp, pairs + i, w, (rd_lane(B, 2u * i, w) + rd_lane(B, 2u * i + 1u, w)) & wmask(w));
    }
    assert(memcmp(out, exp, 16) == 0);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 3. op70 fm=59: VSQXTN (w=1|2, upper 64b zeroed)
  for (int wi = 0; wi < 2; ++wi) {
    const uint8_t w = widths[wi];
    const uint8_t sw = (uint8_t)(w * 2u);
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 2u, 0u, 0u, 59u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm(frame, 0u, A); set_xmm(frame, 2u, B);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    uint8_t out[16], exp[16];
    memset(exp, 0, 16);
    get_xmm(frame, 2u, out);
    const int64_t smin = (w == 1u) ? -128 : -32768;
    const int64_t smax = (w == 1u) ? 127 : 32767;
    for (uint32_t i = 0u; i < 8u / w; ++i) {
      int64_t sv = sext(rd_lane(A, i, sw), sw);
      if (sv < smin) sv = smin; else if (sv > smax) sv = smax;
      wr_lane(exp, i, w, (uint64_t)sv & wmask(w));
    }
    assert(memcmp(out, exp, 16) == 0);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 4. op70 fm=60..63: PCLMUL all 4 (s1, s2) combinations
  for (uint8_t fm = 60u; fm <= 63u; ++fm) {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 0u, 1u, fm, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm(frame, 0u, A); set_xmm(frame, 1u, B);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    uint8_t out[16];
    get_xmm(frame, 0u, out);
    const uint64_t a = (fm & 1u) ? rd64(A + 8u) : rd64(A);
    const uint64_t b = ((fm >> 1) & 1u) ? rd64(B + 8u) : rd64(B);
    uint64_t elo = 0u, ehi = 0u;
    for (uint32_t bit = 0u; bit < 64u; ++bit) {
      if ((b >> bit) & 1ULL) { elo ^= (a << bit); if (bit) ehi ^= (a >> (64u - bit)); }
    }
    assert(rd64(out) == elo && rd64(out + 8u) == ehi);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 5. op71 fm=3..6: VUSHRNI, VUSHRNI2, VRSHRN, VRSHRNPAIR (incl. imm==0 and imm==swbits)
  for (int wi = 0; wi < 3; ++wi) {
    const uint8_t w = widths[wi];
    const uint8_t sw = (uint8_t)(w * 2u);
    const uint64_t swbits = (uint64_t)sw * 8u;
    const uint64_t shs[3] = {0u, (uint64_t)w * 4u, swbits};
    for (uint8_t fm = 3u; fm <= 6u; ++fm) {
      for (int si = 0; si < 3; ++si) {
        const uint64_t sh = shs[si];
        if (fm >= 4u && sh == 0u) continue;
        const size_t len = init_hdr(rec, entry, ft, 1u);
        const uint8_t src2 = (fm == 4u || fm == 6u) ? 1u : 0u;
        emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_SHIFT_I, w, 0u, 0u, src2, fm, 0u, sh);
        seed_frame(frame, entry, nzcv, pf, af);
        set_xmm(frame, 0u, A); set_xmm(frame, 1u, B);
        assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
        uint8_t out[16], exp[16];
        memset(exp, 0, 16);
        get_xmm(frame, 0u, out);
        if (fm == 4u) memcpy(exp, A, 8);
        for (uint32_t h = 0u; h < 2u; ++h) {
          if (fm == 4u && h == 0u) continue;
          if ((fm == 3u || fm == 5u) && h == 1u) continue;
          const uint8_t *in = ((fm == 4u || fm == 6u) && h == 1u) ? B : A;
          for (uint32_t i = 0u; i < 8u / w; ++i) {
            uint64_t x = rd_lane(in, i, sw);
            uint64_t o = (sh == swbits) ? 0u : (x >> sh);
            if (fm == 5u || fm == 6u) o += ((x >> (sh - 1u)) & 1ULL);
            wr_lane(exp + h * 8u, i, w, o & wmask(w));
          }
        }
        assert(memcmp(out, exp, 16) == 0);
        assert_flags_kept(frame, nzcv, pf, af);
      }
    }
  }

  // 6. op71 fm=7..8: VSRSHR (incl. imm=wbits -> 0) & VSQSHL (incl. imm=0 & saturation)
  for (int wi = 0; wi < 4; ++wi) {
    const uint8_t w = widths[wi];
    const uint32_t wbits = (uint32_t)w * 8u;
    const uint64_t smin = (w == 8u) ? 0x8000000000000000ULL : (1ULL << (wbits - 1u));
    const uint64_t smax = (w == 8u) ? 0x7fffffffffffffffULL : ((1ULL << (wbits - 1u)) - 1ULL);
    const uint64_t sh7[2] = {3u, wbits};
    for (int si = 0; si < 2; ++si) {
      const size_t len = init_hdr(rec, entry, ft, 1u);
      emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_SHIFT_I, w, 2u, 0u, 0u, 7u, 0u, sh7[si]);
      seed_frame(frame, entry, nzcv, pf, af);
      set_xmm(frame, 0u, A);
      assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      uint8_t out[16], exp[16];
      get_xmm(frame, 2u, out);
      for (uint32_t i = 0u; i < 16u / w; ++i) {
        uint64_t o = 0u;
        if (sh7[si] < wbits) {
          uint64_t sx = (uint64_t)sext(rd_lane(A, i, w), w);
          uint64_t ashr = (sx >> sh7[si]) | ((sx >> 63u) ? (~0ULL << (64u - sh7[si])) : 0ULL);
          uint64_t rem = sx & ((1ULL << sh7[si]) - 1ULL);
          o = (ashr + (rem >= (1ULL << (sh7[si] - 1u)))) & wmask(w);
        }
        wr_lane(exp, i, w, o);
      }
      assert(memcmp(out, exp, 16) == 0);
      assert_flags_kept(frame, nzcv, pf, af);
    }
    const uint64_t sh8[2] = {0u, 2u};
    for (int si = 0; si < 2; ++si) {
      const size_t len = init_hdr(rec, entry, ft, 1u);
      emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_SHIFT_I, w, 2u, 0u, 0u, 8u, 0u, sh8[si]);
      seed_frame(frame, entry, nzcv, pf, af);
      set_xmm(frame, 0u, A);
      assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      uint8_t out[16], exp[16];
      get_xmm(frame, 2u, out);
      for (uint32_t i = 0u; i < 16u / w; ++i) {
        uint64_t x = rd_lane(A, i, w), o = x;
        if (sh8[si] > 0u) {
          uint64_t sx = (uint64_t)sext(x, w);
          uint64_t shv = (uint64_t)sext((x << sh8[si]) & wmask(w), w);
          uint64_t rev = (shv >> sh8[si]) | ((shv >> 63u) ? (~0ULL << (64u - sh8[si])) : 0ULL);
          o = (rev != sx) ? ((sx >> 63u) ? smin : smax) : (shv & wmask(w));
        }
        wr_lane(exp, i, w, o);
      }
      assert(memcmp(out, exp, 16) == 0);
      assert_flags_kept(frame, nzcv, pf, af);
    }
  }

  // 7. op71 fm=9..10: VSSHLL / VSSHLL2 (w=2|4|8 result lane)
  for (int wi = 1; wi < 4; ++wi) {
    const uint8_t w = widths[wi];
    const uint8_t sw = (uint8_t)(w / 2u);
    const uint64_t sh = 3u;
    for (uint8_t fm = 9u; fm <= 10u; ++fm) {
      const size_t len = init_hdr(rec, entry, ft, 1u);
      emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_SHIFT_I, w, 2u, 0u, 0u, fm, 0u, sh);
      seed_frame(frame, entry, nzcv, pf, af);
      set_xmm(frame, 0u, A);
      assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      uint8_t out[16], exp[16];
      get_xmm(frame, 2u, out);
      const uint32_t n = 16u / w;
      const uint32_t base = (fm == 10u) ? n : 0u;
      for (uint32_t i = 0u; i < n; ++i) {
        uint64_t sv = (uint64_t)sext(rd_lane(A, base + i, sw), sw) & wmask(w);
        wr_lane(exp, i, w, (sv << sh) & wmask(w));
      }
      assert(memcmp(out, exp, 16) == 0);
      assert_flags_kept(frame, nzcv, pf, af);
    }
  }

  // 8. Strict validator rejections (16 cases)
  const struct { uint8_t op, w, dst, src, src2, fm; uint64_t imm; uint32_t err; } neg[] = {
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 4u,  0u, 1u, 2u, 64u, 0ULL,  WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 1u, 2u, 58u, 0ULL,  WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 4u,  0u, 1u, 0u, 59u, 0ULL,  WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 1u,  0u, 1u, 2u, 59u, 0ULL,  WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 8u,  0u, 1u, 2u, 60u, 0ULL,  WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 4u,  0u, 1u, 0u, 11u, 1ULL,  WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 8u,  0u, 1u, 0u, 3u,  1ULL,  WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 1u,  0u, 1u, 0u, 3u,  17ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 1u,  0u, 1u, 2u, 4u,  0ULL,  WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 2u,  0u, 1u, 0u, 5u,  0ULL,  WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 1u,  0u, 1u, 0u, 7u,  9ULL,  WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 1u,  0u, 1u, 0u, 8u,  8ULL,  WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 1u,  0u, 1u, 0u, 9u,  1ULL,  WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 2u,  0u, 1u, 0u, 10u, 8ULL,  WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_CRC32,       16u, 0u, 1u, 2u, 0u,  0ULL,  WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_CRC32,       4u,  0u, 1u, 2u, 1u,  0ULL,  WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
  };
  for (size_t i = 0u; i < sizeof(neg) / sizeof(neg[0]); ++i) {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, neg[i].op, neg[i].w, neg[i].dst, neg[i].src, neg[i].src2, neg[i].fm, 0u, neg[i].imm);
    seed_frame(frame, entry, nzcv, pf, af);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 0 && res.status == neg[i].err);
  }

  printf("PASS: H3-w416-cir-crc-pclmul-pairwise-test (op70 fm=58..63 op71 fm=3..10 op75 crc32 strict_reject=%zu)\n",
         sizeof(neg) / sizeof(neg[0]));
  return 0;
}
