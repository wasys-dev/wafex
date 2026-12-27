// SPDX-License-Identifier: MIT
// H3 W417: executable tests for:
//   WAFEX_CIR3_OP_VEC_ALU_EXT (70u) fm=64..68: VAESIMC, VAESENC, VAESENCLAST, VAESDEC, VAESDECLAST
//   WAFEX_CIR3_OP_VEC_ALU_EXT (70u) fm=69:     VLOADTWOGPRS (w=16, src=lo GPR, src2=hi GPR)
//   WAFEX_CIR3_OP_VEC_ALU_EXT (70u) fm=70..85: NZCVSELECTV (w=4|8|16, cc=fm-70)
//   WAFEX_CIR3_OP_VEC_SHIFT_I (71u) fm=11:     VAESKEYGENASSIST (w=16, imm=RCON 0..255)
// Verified against real x86-64 AES-NI silicon vectors, zero-flag-clobber, aliasing, and strict rejects.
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

int main(void) {
  const uint64_t entry = 0x5000ULL, ft = 0x5010ULL;
  const uint8_t nzcv = 0xb0u;
  const uint32_t pf = 0x5au, af = 0x10u;
  const uint64_t s0 = 0x3322110077665544ULL, s1 = 0xbbaa9988ffeeddccULL;
  const uint64_t k0 = 0x0706050403020100ULL, k1 = 0x0f0e0d0c0b0a0908ULL;
  uint8_t rec[WAFEX_CIR3_HEADER_BYTES + WAFEX_CIR3_RECORD_BYTES];
  uint8_t frame[SnapshotFrameSize];
  WafexColdIR2BResult res;

  // 1. All 5 op70 AES-NI modes (incl. dst==src aliasing)
  const struct { uint8_t fm, src2; uint64_t elo, ehi; } aes_cases[] = {
    {64u, 0u, 0xdd88ffaa99ccbbeeULL, 0x5500772211443366ULL}, // VAESIMC
    {65u, 1u, 0x3ee3e5c34bee9769ULL, 0x1b31920596971347ULL}, // VAESENC
    {66u, 1u, 0xf2aac467e92a831bULL, 0x199df1c8c839e743ULL}, // VAESENCLAST
    {67u, 1u, 0x854d4c2418ee9ee8ULL, 0xef73adf9c89e1ea1ULL}, // VAESDEC
    {68u, 1u, 0x7a64e856659bf886ULL, 0x0d9ac49bf5d9ea2fULL}, // VAESDECLAST
  };
  for (size_t i = 0u; i < sizeof(aes_cases) / sizeof(aes_cases[0]); ++i) {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u /* alias */, 0u, aes_cases[i].src2, aes_cases[i].fm, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm_q(frame, 0u, s0, s1);
    set_xmm_q(frame, 1u, k0, k1);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert_xmm_q(frame, 0u, aes_cases[i].elo, aes_cases[i].ehi);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 2. op71 fm=11: VAESKEYGENASSIST (imm=0x1b)
  {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_SHIFT_I, 16u, 2u, 0u, 0u, 11u, 0u, 0x1bu);
    seed_frame(frame, entry, nzcv, pf, af);
    set_xmm_q(frame, 0u, s0, s1);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert_xmm_q(frame, 2u, 0x63c39399c3938263ULL, 0xc4eaacf5eaaceec4ULL);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 3. op70 fm=69: VLOADTWOGPRS
  {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 3u, 0u, 2u, 69u, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr + 0u * 8u, 0x0123456789abcdefULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 0xfedcba9876543210ULL);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    assert_xmm_q(frame, 3u, 0x0123456789abcdefULL, 0xfedcba9876543210ULL);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 4. op70 fm=70..85: NZCVSELECTV (w=4|8|16, EQ=4 true & false)
  {
    const uint8_t eq_fm = 70u + 4u;
    const uint8_t sw[3] = {4u, 8u, 16u};
    for (int i = 0; i < 3; ++i) {
      const size_t len = init_hdr(rec, entry, ft, 1u);
      emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, sw[i], 0u, 0u, 1u, eq_fm, 0u, 0u);
      // Z=1 -> select src (0)
      seed_frame(frame, entry, 0x40u, pf, af);
      set_xmm_q(frame, 0u, 0x1111222233334444ULL, 0x5555666677778888ULL);
      set_xmm_q(frame, 1u, 0xaaaabbbbccccddddULL, 0xeeeeffff00009999ULL);
      assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      const uint64_t elo = (sw[i] == 4u) ? 0x33334444ULL : 0x1111222233334444ULL;
      const uint64_t ehi = (sw[i] == 16u) ? 0x5555666677778888ULL : 0ULL;
      assert_xmm_q(frame, 0u, elo, ehi);
      assert_flags_kept(frame, 0x40u, pf, af);
      // Z=0 -> select src2 (1)
      seed_frame(frame, entry, 0x00u, pf, af);
      set_xmm_q(frame, 0u, 0x1111222233334444ULL, 0x5555666677778888ULL);
      set_xmm_q(frame, 1u, 0xaaaabbbbccccddddULL, 0xeeeeffff00009999ULL);
      assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
      const uint64_t flo = (sw[i] == 4u) ? 0xccccddddULL : 0xaaaabbbbccccddddULL;
      const uint64_t fhi = (sw[i] == 16u) ? 0xeeeeffff00009999ULL : 0ULL;
      assert_xmm_q(frame, 0u, flo, fhi);
      assert_flags_kept(frame, 0x00u, pf, af);
    }
  }

  // 5. Strict validator rejections (10 cases)
  const struct { uint8_t op, w, dst, src, src2, fm; uint64_t imm; uint32_t err; } neg[] = {
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 1u, 2u, 86u, 0ULL,   WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 8u,  0u, 1u, 0u, 64u, 0ULL,   WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 1u, 2u, 64u, 0ULL,   WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 8u,  0u, 1u, 2u, 65u, 0ULL,   WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 8u,  0u, 0u, 2u, 69u, 0ULL,   WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 20u, 0u, 69u, 0ULL,  WAFEX_CIR3_ERR_UNDEF_TEMP},
    {WAFEX_CIR3_OP_VEC_ALU_EXT, 2u,  0u, 1u, 2u, 74u, 0ULL,   WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 16u, 0u, 1u, 0u, 12u, 0ULL,   WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 8u,  0u, 1u, 0u, 11u, 0ULL,   WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_SHIFT_I, 16u, 0u, 1u, 0u, 11u, 256ULL, WAFEX_CIR3_ERR_BAD_OPERAND},
  };
  for (size_t i = 0u; i < sizeof(neg) / sizeof(neg[0]); ++i) {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, neg[i].op, neg[i].w, neg[i].dst, neg[i].src, neg[i].src2, neg[i].fm, 0u, neg[i].imm);
    seed_frame(frame, entry, nzcv, pf, af);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 0 && res.status == neg[i].err);
  }

  printf("PASS: H3-w417-cir-aes-simd-test (op70 fm=64..85 op71 fm=11 aesni_silicon vloadtwogprs nzcvselectv strict_reject=%zu)\n",
         sizeof(neg) / sizeof(neg[0]));
  return 0;
}
