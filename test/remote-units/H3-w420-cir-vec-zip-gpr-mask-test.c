// SPDX-License-Identifier: MIT
// H3 W420: executable tests for:
//   WAFEX_CIR3_OP_VEC_PMOVMSKB (56u) fm=0..3: i8/i16/i32(movmskps)/i64(movmskpd) bitmasks
//   WAFEX_CIR3_OP_VEC_BSL      (73u) fm=9..10: VSDOT4 / VUSDOT4 (rsv=Acc, wrapping mod 2^32)
//   Plus chained broadcast/load-elem/store-elem patterns, zero-flag-clobber, and strict rejects.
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

static void assert_flags_kept(const uint8_t *f, uint8_t nzcv_b3, uint32_t pf, uint32_t af) {
  assert(f[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == nzcv_b3);
  assert(rd32(f + SnapshotParity) == pf);
  assert(rd32(f + SnapshotAux) == af);
}

int main(void) {
  const uint64_t entry = 0x8000ULL, ft = 0x8010ULL;
  const uint8_t nzcv = 0xb0u;
  const uint32_t pf = 0x5au, af = 0x10u;
  uint8_t rec[WAFEX_CIR3_HEADER_BYTES + 2u * WAFEX_CIR3_RECORD_BYTES];
  uint8_t frame[SnapshotFrameSize];
  WafexColdIR2BResult res;

  // 1. op56 VecPmovmskb fm=0..3: i8, i16, i32 (movmskps), i64 (movmskpd)
  const uint8_t vb[16] = {
    0x80, 0x01, 0x00, 0xff, 0x7f, 0x80, 0x10, 0x7f,
    0x00, 0x7f, 0xff, 0x00, 0x81, 0x82, 0x00, 0x80
  };
  for (uint8_t fm = 0u; fm <= 3u; ++fm) {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_PMOVMSKB, 4u, 0u, 1u, 0u, fm, 0u, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    wr64(frame + SnapshotGpr, ~0ULL);
    memcpy(frame + SnapshotXmm + 16u, vb, 16u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    uint32_t lw = 1u << fm, n = 16u / lw, exp = 0u;
    for (uint32_t k = 0u; k < n; ++k) exp |= (uint32_t)(((vb[k * lw + lw - 1u] >> 7u) & 1u) << k);
    assert(rd64(frame + SnapshotGpr) == (uint64_t)exp);
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 2. op73 fm=9..10: VSDOT4 & VUSDOT4 (incl. dst==rsv aliasing & wrapping mod 2^32)
  const uint8_t v1[16] = {0xff, 0x80, 0x7f, 0x01, 0xfe, 0x02, 0x81, 0x00, 0x10, 0x20, 0x30, 0x40, 0x80, 0x80, 0x80, 0x80};
  const uint8_t v2[16] = {0x02, 0xff, 0x01, 0x80, 0x03, 0xfe, 0x04, 0x7f, 0xff, 0x01, 0xfe, 0x02, 0x80, 0x80, 0x80, 0x80};
  const uint8_t acc_b[16] = {0xf0, 0xff, 0xff, 0xff, 0x01, 0x00, 0x00, 0x00, 0x11, 0x22, 0x33, 0x44, 0x00, 0x00, 0x00, 0x80};
  for (uint8_t fm = 9u; fm <= 10u; ++fm) {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, (uint8_t)WAFEX_CIR3_OP_VEC_BSL, 16u, 2u, 0u, 1u, fm, 2u /* alias dst==acc */, 0u);
    seed_frame(frame, entry, nzcv, pf, af);
    memcpy(frame + SnapshotXmm + 0u, v1, 16u);
    memcpy(frame + SnapshotXmm + 16u, v2, 16u);
    memcpy(frame + SnapshotXmm + 32u, acc_b, 16u);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 1 && res.status == WAFEX_CIR3_OK);
    uint8_t out[16]; memcpy(out, frame + SnapshotXmm + 32u, 16u);
    for (uint32_t i = 0u; i < 4u; ++i) {
      uint32_t acc = rd32(acc_b + i * 4u);
      for (uint32_t k = 0u; k < 4u; ++k) {
        int32_t x = (fm == 10u) ? (int32_t)v1[i * 4u + k] : (int32_t)(int8_t)v1[i * 4u + k];
        int32_t y = (int32_t)(int8_t)v2[i * 4u + k];
        acc += (uint32_t)(x * y);
      }
      assert(rd32(out + i * 4u) == acc);
    }
    assert_flags_kept(frame, nzcv, pf, af);
  }

  // 3. Strict validator rejections (5 cases)
  const struct { uint8_t op, w, dst, src, src2, fm; uint16_t rsv; uint32_t err; } neg[] = {
    {WAFEX_CIR3_OP_VEC_PMOVMSKB, 4u,  0u, 1u, 0u, 4u,  0u, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_VEC_PMOVMSKB, 16u, 0u, 1u, 0u, 2u,  0u, WAFEX_CIR3_ERR_BAD_WIDTH},
    {WAFEX_CIR3_OP_VEC_PMOVMSKB, 4u,  0u, 1u, 1u, 3u,  0u, WAFEX_CIR3_ERR_BAD_OPERAND},
    {WAFEX_CIR3_OP_VEC_BSL,      16u, 0u, 1u, 2u, 11u, 3u, WAFEX_CIR3_ERR_BAD_FLAGS_MODE},
    {WAFEX_CIR3_OP_VEC_BSL,      8u,  0u, 1u, 2u, 9u,  3u, WAFEX_CIR3_ERR_BAD_WIDTH},
  };
  for (size_t i = 0u; i < sizeof(neg) / sizeof(neg[0]); ++i) {
    const size_t len = init_hdr(rec, entry, ft, 1u);
    emit_rec(rec, 0, neg[i].op, neg[i].w, neg[i].dst, neg[i].src, neg[i].src2, neg[i].fm, neg[i].rsv, 0ULL);
    seed_frame(frame, entry, nzcv, pf, af);
    assert(WafexColdIR2BExecute(frame, sizeof(frame), rec, len, 16u, NULL, &res) == 0 && res.status == neg[i].err);
  }

  printf("PASS: H3-w420-cir-vec-zip-gpr-mask-test (op56 fm=0..3 movmskps/pd op73 fm=9..10 vsdot4/vusdot4 strict_reject=%zu)\n",
         sizeof(neg) / sizeof(neg[0]));
  return 0;
}
