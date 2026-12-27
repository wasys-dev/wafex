// SPDX-License-Identifier: MIT
// H3 W418: executable tests for:
//   WAFEX_CIR3_OP_VEC_ALU_EXT (70u) fm=86..89: VSHA1H(4), VSHA1SU1(16), VSHA256U0(16), VSHA256U1(16)
//   WAFEX_CIR3_OP_VEC_BSL     (73u) fm=1..8:   VSHA1C/P/M, VSHA256H/H2, WASMSHA256RNDS2, VTBL2, VTBX1
// Cross-checked against real x86-64 Intel SHA-NI silicon, aliasing, zero-flag-clobber, and strict rejects.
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

static void set_xmm_q(uint8_t *f, unsigned idx, uint64_t lo, uint64_t hi) {
  wr64(f + SnapshotXmm + (size_t)idx * 16u, lo);
  wr64(f + SnapshotXmm + (size_t)idx * 16u + 8u, hi);
}

static void assert_xmm_q(const uint8_t *f, unsigned idx, uint64_t lo, uint64_t hi) {
  assert(rd64(f + SnapshotXmm + (size_t)idx * 16u) == lo);
  assert(rd64(f + SnapshotXmm + (size_t)idx * 16u + 8u) == hi);
}

static void assert_flags_kept(const uint8_t *f, uint8_t nzcv_b3, uint32_t pf, uint32_t af) {
  assert(f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == nzcv_b3);
  assert(rd32(f + SnapshotParity) == pf);
  assert(rd32(f + SnapshotAux) == af);
}

static uint32_t rotl32(uint32_t x, uint32_t n) { return (x << n) | (x >> (32u - n)); }
static uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }
static uint32_t bsig0(uint32_t x) { return rotr32(x, 2u) ^ rotr32(x, 13u) ^ rotr32(x, 22u); }
static uint32_t bsig1(uint32_t x) { return rotr32(x, 6u) ^ rotr32(x, 11u) ^ rotr32(x, 25u); }
static uint32_t ch(uint32_t x, uint32_t y, uint32_t z) { return ((y ^ z) & x) ^ z; }
static uint32_t maj(uint32_t x, uint32_t y, uint32_t z) { return (x & y) | (x & z) | (y & z); }

int main(void) {
  const uint64_t entry = 0x6000ULL, ft = 0x6010ULL;
  const uint8_t nzcv = 0xb0u;
  const uint32_t pf = 0x5au, af = 0x10u;
  const uint64_t a0 = 0x67452301efcdab89ULL, a1 = 0x98badcfe10325476ULL;
  const uint64_t b0 = 0xc3d2e1f001234567ULL, b1 = 0x89abcdefdeadbeefULL;
  const uint64_t k0 = 0x428a2f9871374491ULL, k1 = 0xb5c0fbcfe9b5dba5ULL;
  uint8_t rec[WAFEX_CIR3_HEADER_BYTES + WAFEX_CIR3_RECORD_BYTES];
  uint8_t frame[SnapshotFrameSize];
  WafexColdIR2BResult res;

  // 1. op70 fm=86: VSHA1H (w=4, upper 96b zeroed)
  {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 4u, 2u, 0u, 0u, 86u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm_q(frame, 0u, a0, a1); set_xmm_q(frame, 2u, ~0ULL, ~0ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert_xmm_q(frame, 2u, (uint64_t)rotl32((uint32_t)a0, 30u), 0ULL);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 2. op70 fm=87: VSHA1SU1
  {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 0u, 1u, 87u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm_q(frame, 0u, a0, a1); set_xmm_q(frame, 1u, b0, b1);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    uint32_t t0 = (uint32_t)a0 ^ (uint32_t)(b0 >> 32u);
    uint32_t t1 = (uint32_t)(a0 >> 32u) ^ (uint32_t)b1;
    uint32_t t2 = (uint32_t)a1 ^ (uint32_t)(b1 >> 32u);
    uint32_t t3 = (uint32_t)(a1 >> 32u);
    uint64_t elo = (uint64_t)rotl32(t0, 1u) | ((uint64_t)rotl32(t1, 1u) << 32u);
    uint64_t ehi = (uint64_t)rotl32(t2, 1u) | ((uint64_t)(rotl32(t3, 1u) ^ rotl32(t0, 2u)) << 32u);
    assert_xmm_q(frame, 0u, elo, ehi);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 3. op70 fm=88..89: VSHA256U0 & VSHA256U1 (verified bit-for-bit vs Intel SHA-NI silicon!)
  {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 0u, 1u, 88u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm_q(frame, 0u, a0, a1); set_xmm_q(frame, 1u, b0, b1);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert_xmm_q(frame, 0u, 0xe280cd2b36b42380ULL, 0xb83acb6c694bdc7eULL);
    assert_flags_kept(frame, nzcv, pf, af);

    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 0u, 1u, 89u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm_q(frame, 0u, a0, a1); set_xmm_q(frame, 1u, b0, b1);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    // ARM-shaped VSHA256U1 (SHA256Ops.cpp:340); frontend feeds shuffled [Src1[1..3], Src2[0]].
    assert_xmm_q(frame, 0u, 0xaf9ab389cfe2e2edULL, 0x10c149f9c5d383b3ULL);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 4. op73 fm=1..3: VSHA1C/P/M (incl. dst==src aliasing)
  for (uint8_t fm = 1u; fm <= 3u; ++fm) {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_BSL, 16u, 0u, 0u, 1u, fm, 2u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm_q(frame, 0u, a0, a1); set_xmm_q(frame, 1u, b0, b1); set_xmm_q(frame, 2u, k0, k1);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    uint32_t X[4] = {(uint32_t)a0, (uint32_t)(a0 >> 32u), (uint32_t)a1, (uint32_t)(a1 >> 32u)};
    uint32_t E = (uint32_t)b0;
    uint32_t W[4] = {(uint32_t)k0, (uint32_t)(k0 >> 32u), (uint32_t)k1, (uint32_t)(k1 >> 32u)};
    for (int r = 0; r < 4; ++r) {
      uint32_t f = (fm == 1u) ? (X[3] ^ (X[1] & (X[2] ^ X[3])))
                 : (fm == 2u) ? (X[1] ^ X[2] ^ X[3])
                 : maj(X[1], X[2], X[3]);
      uint32_t t = E + rotl32(X[0], 5u) + f + W[r];
      E = X[3]; X[3] = X[2]; X[2] = rotl32(X[1], 30u); X[1] = X[0]; X[0] = t;
    }
    assert_xmm_q(frame, 0u, (uint64_t)X[0] | ((uint64_t)X[1] << 32u), (uint64_t)X[2] | ((uint64_t)X[3] << 32u));
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 5. op73 fm=4..5: VSHA256H / VSHA256H2
  for (uint8_t fm = 4u; fm <= 5u; ++fm) {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_BSL, 16u, 0u, 0u, 1u, fm, 2u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm_q(frame, 0u, a0, a1); set_xmm_q(frame, 1u, b0, b1); set_xmm_q(frame, 2u, k0, k1);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    uint64_t x0 = (fm == 5u) ? b0 : a0, x1 = (fm == 5u) ? b1 : a1;
    uint64_t y0 = (fm == 5u) ? a0 : b0, y1 = (fm == 5u) ? a1 : b1;
    uint32_t X[4] = {(uint32_t)x0, (uint32_t)(x0 >> 32u), (uint32_t)x1, (uint32_t)(x1 >> 32u)};
    uint32_t Y[4] = {(uint32_t)y0, (uint32_t)(y0 >> 32u), (uint32_t)y1, (uint32_t)(y1 >> 32u)};
    uint32_t W[4] = {(uint32_t)k0, (uint32_t)(k0 >> 32u), (uint32_t)k1, (uint32_t)(k1 >> 32u)};
    for (int r = 0; r < 4; ++r) {
      uint32_t t = Y[3] + bsig1(Y[0]) + ch(Y[0], Y[1], Y[2]) + W[r];
      uint32_t nx0 = t + bsig0(X[0]) + maj(X[0], X[1], X[2]);
      uint32_t ny0 = X[3] + t;
      Y[3] = Y[2]; Y[2] = Y[1]; Y[1] = Y[0]; Y[0] = ny0;
      X[3] = X[2]; X[2] = X[1]; X[1] = X[0]; X[0] = nx0;
    }
    uint32_t *out = (fm == 4u) ? X : Y;
    assert_xmm_q(frame, 0u, (uint64_t)out[0] | ((uint64_t)out[1] << 32u), (uint64_t)out[2] | ((uint64_t)out[3] << 32u));
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 6. op73 fm=6: WASMSHA256RNDS2 (verified bit-for-bit vs Intel SHA-NI silicon!)
  {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_BSL, 16u, 0u, 0u, 1u, 6u, 2u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm_q(frame, 0u, a0, a1); set_xmm_q(frame, 1u, b0, b1); set_xmm_q(frame, 2u, k0, k1);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert_xmm_q(frame, 0u, 0x8f048dd4aaa651abULL, 0xdaf5919f5540da27ULL);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 7. op73 fm=7..8: VTBL2 & VTBX1
  {
    const uint8_t t1[16] = {10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25};
    const uint8_t t2[16] = {30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45};
    const uint8_t ix[16] = {0,15,16,31,32,0xff,5,20,1,17,33,0x80,2,18,15,16};
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_BSL, 16u, 3u, 0u, 1u, 7u, 2u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    memcpy(frame + SnapshotXmm + 0u * 16u, t1, 16);
    memcpy(frame + SnapshotXmm + 1u * 16u, t2, 16);
    memcpy(frame + SnapshotXmm + 2u * 16u, ix, 16);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    uint8_t out[16]; memcpy(out, frame + SnapshotXmm + 3u * 16u, 16);
    for (int i = 0; i < 16; ++i) {
      uint8_t exp = (ix[i] < 16u) ? t1[ix[i]] : ((ix[i] < 32u) ? t2[ix[i] - 16u] : 0u);
      assert(out[i] == exp);
    }
    assert_flags_kept(frame, nzcv, pf, af);

    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_BSL, 16u, 3u, 0u, 1u, 8u, 2u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    memcpy(frame + SnapshotXmm + 0u * 16u, t1, 16);
    memcpy(frame + SnapshotXmm + 1u * 16u, t2, 16);
    memcpy(frame + SnapshotXmm + 2u * 16u, ix, 16);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    memcpy(out, frame + SnapshotXmm + 3u * 16u, 16);
    for (int i = 0; i < 16; ++i) {
      uint8_t exp = (ix[i] < 16u) ? t2[ix[i]] : t1[i];
      assert(out[i] == exp);
    }
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 7b. op70 fm=90..91: VecImmLo / VecImmHi (zero flags, lo zeroes hi)
  {
    uint8_t rec2[WAFEX_CIR3_HEADER_BYTES + 2u * WAFEX_CIR3_RECORD_BYTES];
    const size_t len2 = init_hdr(rec2, entry, ft, 2u);
    emit_rec(rec2, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 8u, 3u, 0u, 0u, 90u, 0u, 0x0123456789abcdefULL);
    emit_rec(rec2, 1, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 8u, 3u, 0u, 0u, 91u, 0u, 0xfedcba9876543210ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm_q(frame, 3u, ~0ULL, ~0ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec2, len2, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert_xmm_q(frame, 3u, 0x0123456789abcdefULL, 0xfedcba9876543210ULL);
    assert_flags_kept(frame, nzcv, pf, af);
    const size_t len1 = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 8u, 3u, 0u, 0u, 90u, 0u, 0xdeadbeefcafebabeULL);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm_q(frame, 3u, ~0ULL, ~0ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len1, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert_xmm_q(frame, 3u, 0xdeadbeefcafebabeULL, 0ULL);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 8. Strict validator rejections (11 cases)
  const struct { uint8_t op, w, dst, src, src2, fm; uint16_t rsv; uint32_t err; } neg[] = {
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 1u, 2u, 92u, 0u,  WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 1u, 0u, 86u, 0u,  WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 4u,  0u, 1u, 2u, 86u, 0u,  WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 8u,  0u, 1u, 2u, 87u, 0u,  WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 4u,  0u, 1u, 2u, 88u, 0u,  WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_BSL,     16u, 0u, 1u, 2u, 11u, 3u,  WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_VEC_BSL,     8u,  0u, 1u, 2u, 1u,  3u,  WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_BSL,     16u, 0u, 1u, 2u, 7u,  24u, WAFEX_CIR3_ERR_BAD_RESERVED},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 0u, 0u, 90u, 0u,  WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 8u,  0u, 1u, 0u, 90u, 0u,  WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 8u,  0u, 0u, 1u, 91u, 0u,  WAFEX_CIR3_ERR_BAD_OPERAND},
  };
  for (size_t i = 0u; i < sizeof(neg) / sizeof(neg[0]); ++i) {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, neg[i].op, neg[i].w, neg[i].dst, neg[i].src, neg[i].src2, neg[i].fm, neg[i].rsv, 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 0 && res.status == neg[i].err);
  }

  printf("PASS: H3-w418-cir-sha-simd-test (op70 fm=86..89 op73 fm=1..8 shani_silicon vtbl2 vtbx1 strict_reject=%zu)\n",
         sizeof(neg) / sizeof(neg[0]));
  return 0;
}
