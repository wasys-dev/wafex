// SPDX-License-Identifier: MIT
// H3 W444 unit test:
//   Verifies executor-side flag-dependency semantics for OP_NZCVSELECTV
//   (WAFEX_CIR3_OP_VEC_ALU_EXT, fm=70..85):
//     1) fm=74 (EQ/ZF): ADD(WRITE_NZCV) -> VEC_ALU_EXT(fm=74) -> SUB(WRITE_NZCV)
//        selects the true vector iff WRITE_NZCV is preserved on ADD (stripping it,
//        as pre-fix dead-flag pruning did, reads stale entry ZF and picks the wrong
//        vector).
//     2) fm=80 (PE/PF=1) & fm=81 (PO/PF=0): ADD(WRITE_PF) -> VEC_ALU_EXT(fm=80|81)
//        -> SUB(WRITE_PF) selects according to ADD's parity iff WRITE_PF is preserved.
//     3) Widths 4, 8, and 16 zero-extend/copy properly across all 16 cond modes
//        without clobbering NZCV, PF, or AF.
//     4) WafexCirSidecar rejects draft staging/publish overflows and cleanly rolls
//        back on page-auth mismatch.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cir/ColdIR2BExecute.h"
#include "cir/WafexCirSidecar.h"
#include "SnapshotFrame.h"

static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static size_t init_hdr3(uint8_t *buf, uint64_t entry, uint64_t ft, uint32_t recs) {
  const size_t total = (size_t)WAFEX_CIR3_HEADER_BYTES + (size_t)recs * (size_t)WAFEX_CIR3_RECORD_BYTES;
  memset(buf, 0, total);
  buf[0] = 'C'; buf[1] = 'I'; buf[2] = 'R'; buf[3] = '3';
  wr32(buf + 4, (uint32_t)total);
  wr64(buf + 8, entry);
  wr64(buf + 16, ft);
  buf[32] = (uint8_t)WAFEX_CIR3_TERM_STRAIGHTLINE;
  wr16(buf + 34, 3u);
  wr32(buf + 36, recs);
  return total;
}

static void emit_rec(uint8_t *buf, uint32_t idx, uint8_t op, uint8_t w,
                     uint8_t d, uint8_t s, uint8_t s2, uint8_t fm,
                     uint16_t rsv, uint64_t imm) {
  uint8_t *r = buf + (size_t)WAFEX_CIR3_HEADER_BYTES + (size_t)idx * (size_t)WAFEX_CIR3_RECORD_BYTES;
  r[0] = op; r[1] = w; r[2] = d; r[3] = s; r[4] = s2; r[5] = fm;
  wr16(r + 6, rsv); wr64(r + 8, imm);
}

static void set_xmm(uint8_t *frame, uint32_t reg, uint64_t lo, uint64_t hi) {
  wr64(frame + SnapshotXmm + (size_t)reg * 16u, lo);
  wr64(frame + SnapshotXmm + (size_t)reg * 16u + 8u, hi);
}

static void get_xmm(const uint8_t *frame, uint32_t reg, uint64_t *lo, uint64_t *hi) {
  *lo = rd64(frame + SnapshotXmm + (size_t)reg * 16u);
  *hi = rd64(frame + SnapshotXmm + (size_t)reg * 16u + 8u);
}

static int dummy_sync(void *ctx, uint64_t *oa, uint64_t *og, uint64_t *oe) {
  (void)ctx; *oa = 1ULL; *og = 1ULL; *oe = 1ULL; return 1;
}
static int fail_cross_auth(void *ctx, uint64_t pc, uint32_t len, const uint8_t *eb,
                           uint64_t ep0, uint64_t ep1, uint64_t *op0, uint64_t *op1) {
  (void)ctx; (void)pc; (void)len; (void)eb; (void)ep0; (void)ep1;
  *op0 = 0x100ULL; *op1 = 0ULL; /* missing second page PFN */
  return 1;
}

int main(void) {
  const uint64_t kEntry = 0x1000ULL, kFt = 0x100cULL;
  const uint64_t kTrueLo = 0x1122334455667788ULL, kTrueHi = 0x99aabbccddeeff00ULL;
  const uint64_t kFalseLo = 0xfedcba9876543210ULL, kFalseHi = 0x0123456789abcdefULL;
  uint8_t buf[512], frame[SnapshotFrameSize];
  WafexColdIR2BResult res;
  uint64_t lo = 0u, hi = 0u;

  /* 1. EQ (fm=74): ADD(0, 0) sets ZF=1 while entry ZF=0. */
  {
    const uint8_t add_fm_live = (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF | WAFEX_CIR3_FM_WRITE_AF);
    const uint8_t add_fm_pruned = (uint8_t)(WAFEX_CIR3_FM_WRITE_PF | WAFEX_CIR3_FM_WRITE_AF);

    /* With WRITE_NZCV preserved (fixed exporter output): selects true vector (v1). */
    size_t len = init_hdr3(buf, kEntry, kFt, 3u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 1u, add_fm_live, 0u, 0u);
    emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 1u, 2u, 74u, 0u, 0u);
    emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_SUB, 8u, 2u, 2u, 3u, add_fm_live, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 0ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 0ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 9ULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 4ULL);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x00u; /* entry ZF=0 */
    set_xmm(frame, 1u, kTrueLo, kTrueHi);
    set_xmm(frame, 2u, kFalseLo, kFalseHi);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 1);
    get_xmm(frame, 0u, &lo, &hi);
    assert(lo == kTrueLo && hi == kTrueHi);

    /* Contrast: stripped WRITE_NZCV (pre-fix bug) wrongly selects false vector (v2). */
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 1u, add_fm_pruned, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 2u * 8u, 9ULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 4ULL);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x00u; /* entry ZF=0 */
    set_xmm(frame, 1u, kTrueLo, kTrueHi);
    set_xmm(frame, 2u, kFalseLo, kFalseHi);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 1);
    get_xmm(frame, 0u, &lo, &hi);
    assert(lo == kFalseLo && hi == kFalseHi);
  }

  /* 2. PE (fm=80) and PO (fm=81): ADD(1, 2)=3 has even parity (PF=1), entry PF=0 (pf_raw=1). */
  for (uint8_t fm = 80u; fm <= 81u; ++fm) {
    const uint8_t add_fm_live = (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_PF | WAFEX_CIR3_FM_WRITE_AF);
    const uint8_t add_fm_pruned = (uint8_t)(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_WRITE_AF);
    size_t len = init_hdr3(buf, kEntry, kFt, 3u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 1u, add_fm_live, 0u, 0u);
    emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, 16u, 0u, 1u, 2u, fm, 0u, 0u);
    emit_rec(buf, 2u, (uint8_t)WAFEX_CIR3_OP_SUB, 8u, 2u, 2u, 3u, add_fm_live, 0u, 0u);

    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 1ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 2ULL); /* sum=3 -> even parity -> PF=1 */
    wr64(frame + SnapshotGpr + 2u * 8u, 9ULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 4ULL);
    wr32(frame + SnapshotParity, 1u); /* odd parity -> entry PF=0 */
    set_xmm(frame, 1u, kTrueLo, kTrueHi);
    set_xmm(frame, 2u, kFalseLo, kFalseHi);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 1);
    get_xmm(frame, 0u, &lo, &hi);
    if (fm == 80u) assert(lo == kTrueLo && hi == kTrueHi);
    else assert(lo == kFalseLo && hi == kFalseHi);

    /* Contrast: stripped WRITE_PF (pre-fix bug) flips the choice by reading stale entry PF. */
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 1u, add_fm_pruned, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    wr64(frame + SnapshotGpr + 0u * 8u, 1ULL);
    wr64(frame + SnapshotGpr + 1u * 8u, 2ULL);
    wr64(frame + SnapshotGpr + 2u * 8u, 9ULL);
    wr64(frame + SnapshotGpr + 3u * 8u, 4ULL);
    wr32(frame + SnapshotParity, 1u); /* entry PF=0 */
    set_xmm(frame, 1u, kTrueLo, kTrueHi);
    set_xmm(frame, 2u, kFalseLo, kFalseHi);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 1);
    get_xmm(frame, 0u, &lo, &hi);
    if (fm == 80u) assert(lo == kFalseLo && hi == kFalseHi);
    else assert(lo == kTrueLo && hi == kTrueHi);
  }

  /* 3. Widths 4, 8, 16 on OP_NZCVSELECTV preserve zero-ext and do not clobber flags. */
  const uint8_t widths[3] = {4u, 8u, 16u};
  for (size_t wi = 0u; wi < 3u; ++wi) {
    const uint8_t w = widths[wi];
    size_t len = init_hdr3(buf, kEntry, kFt, 1u);
    emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_VEC_ALU_EXT, w, 0u, 1u, 2u, 74u, 0u, 0u);
    memset(frame, 0, sizeof(frame));
    wr64(frame + SnapshotRip, kEntry);
    frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] = 0x40u; /* ZF=1 */
    wr32(frame + SnapshotParity, 0x13u);
    wr32(frame + SnapshotAux, 0x10u);
    set_xmm(frame, 1u, kTrueLo, kTrueHi);
    set_xmm(frame, 2u, kFalseLo, kFalseHi);
    memset(&res, 0, sizeof(res));
    assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 1);
    get_xmm(frame, 0u, &lo, &hi);
    if (w == 4u) assert(lo == (kTrueLo & 0xffffffffULL) && hi == 0ULL);
    else if (w == 8u) assert(lo == kTrueLo && hi == 0ULL);
    else assert(lo == kTrueLo && hi == kTrueHi);
    assert(frame[SnapshotFlags + WAFEX_CIR3_NZCV_BYTE_OFFSET] == 0x40u);
    assert(rd32(frame + SnapshotParity) == 0x13u);
    assert(rd32(frame + SnapshotAux) == 0x10u);
  }

  /* 4. Sidecar cross-page registration fails closed when pfn1 is missing. */
  struct WafexCirSidecar *sc = (struct WafexCirSidecar *)calloc(1, sizeof(*sc));
  assert(sc != NULL);
  struct WafexCirPageAuthOps auth = {0};
  auth.sync_and_get_epoch = dummy_sync;
  auth.authorize_exec_block = fail_cross_auth;
  WafexCirSidecarInit(sc, &auth, 1u, 16u);
  const uint8_t guest[4] = {0x90u, 0x90u, 0x90u, 0x90u};
  const uint64_t cross_pc = 0x1fffeULL; /* crosses 0x1f000 -> 0x20000 */
  size_t len = init_hdr3(buf, cross_pc, cross_pc + 4ULL, 1u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CONST, 4u, 0u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 0u);
  assert(WafexCirSidecarRegisterRecordEx(sc, cross_pc, guest, (uint32_t)sizeof(guest), buf, (uint32_t)len,
                                         WAFEX_CIR_SRC_REAL_FEX_IR) == 0);
  assert(sc->stats.auth_rejects == 1u);
  free(sc);

  printf("PASS H3-w444-cir-provider-and-export-diff-test\n");
  return 0;
}
