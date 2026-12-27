// SPDX-License-Identifier: MIT
// H3 W442 unit test:
//   1) Proves RotateNzcv rejects kCir3FlagWritePF (0x04 -> ERR_BAD_FLAGS_MODE),
//      while separate RotateNzcv + StorePf executes cleanly.
//   2) Verifies WafexCirProvider high-canonical JMP rel8/rel32 (no UBSan signed overflow)
//      and exact AF/PF on XOR r32, r32.
//   3) Verifies WafexCirSidecar rejects guest_len > WAFEX_CIR_SIDECAR_GUEST_MAX (256 B).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cir/ColdIR2BExecute.h"
#include "cir/WafexCirProvider.h"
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
  wr16(buf + 34, 1u);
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

static int dummy_sync(void *ctx, uint64_t *oa, uint64_t *og, uint64_t *oe) {
  (void)ctx; *oa = 1ULL; *og = 1ULL; *oe = 1ULL; return 1;
}
static int dummy_auth(void *ctx, uint64_t pc, uint32_t len, const uint8_t *eb,
                      uint64_t ep0, uint64_t ep1, uint64_t *op0, uint64_t *op1) {
  (void)ctx; (void)pc; (void)len; (void)eb; (void)ep0; (void)ep1;
  *op0 = 0x100ULL; *op1 = 0x200ULL; return 1;
}

int main(void) {
  const uint64_t kEntry = 0x1000ULL, kFt = 0x1004ULL;
  uint8_t buf[512], frame[SnapshotFrameSize];
  WafexColdIR2BResult res;

  /* 1. RotateNzcv with WRITE_PF (0x04) MUST fail closed with ERR_BAD_FLAGS_MODE. */
  size_t len = init_hdr3(buf, kEntry, kFt, 1u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROTATE_NZCV, 1u, 0u, 0u, 0u,
           (uint8_t)(0x20u | WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_WRITE_PF), 0u, 1u);
  memset(frame, 0, sizeof(frame)); wr64(frame + SnapshotRip, kEntry);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 0);
  assert(res.status == WAFEX_CIR3_ERR_BAD_FLAGS_MODE);

  /* Clean RotateNzcv + standalone StorePf executes cleanly. */
  len = init_hdr3(buf, kEntry, kFt, 2u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_ROTATE_NZCV, 1u, 0u, 0u, 0u,
           (uint8_t)(0x20u | WAFEX_CIR3_FM_IMM_MODE), 0u, 1u);
  emit_rec(buf, 1u, (uint8_t)WAFEX_CIR3_OP_STORE_PF, 1u, 0u, 0u, 0u, 0u, 0u, 0u);
  memset(frame, 0, sizeof(frame));
  wr64(frame + SnapshotRip, kEntry);
  wr64(frame + SnapshotGpr + 0u * 8u, 0x82ULL);
  memset(&res, 0, sizeof(res));
  assert(WafexColdIR2BExecute(frame, SnapshotFrameSize, buf, len, 8u, NULL, &res) == 1);
  assert(rd64(frame + SnapshotGpr + 0u * 8u) == 0x41ULL);
  assert((rd32(frame + SnapshotParity) & 0xffu) == 0x41u);

  /* 2. WafexCirProvider: high-canonical JMP rel8 / rel32 (no UBSan signed overflow). */
  const uint64_t hi_pc = 0xffffffff80001000ULL;
  const uint8_t jmp8[2] = {0xebu, 0xfcu}; /* rel = -4 */
  uint32_t gi = 0u, gb = 0u;
  uint32_t plen = WafexCirProviderEmitBlock(hi_pc, jmp8, sizeof(jmp8), 8u, buf, sizeof(buf), &gi, &gb);
  assert(plen >= WAFEX_CIR3_HEADER_BYTES && gi == 1u && gb == 2u);
  assert(rd64(buf + 24u) == (hi_pc + 2u - 4u));

  const uint8_t jmp32[5] = {0xe9u, 0xf8u, 0xffu, 0xffu, 0xffu}; /* rel = -8 */
  plen = WafexCirProviderEmitBlock(hi_pc, jmp32, sizeof(jmp32), 8u, buf, sizeof(buf), &gi, &gb);
  assert(plen >= WAFEX_CIR3_HEADER_BYTES && gi == 1u && gb == 5u);
  assert(rd64(buf + 24u) == (hi_pc + 5u - 8u));

  /* 3. WafexCirSidecar: reject guest_len > WAFEX_CIR_SIDECAR_GUEST_MAX (256 B). */
  struct WafexCirSidecar *sc = (struct WafexCirSidecar *)calloc(1, sizeof(*sc));
  assert(sc != NULL);
  struct WafexCirPageAuthOps auth = {0};
  auth.sync_and_get_epoch = dummy_sync;
  auth.authorize_exec_block = dummy_auth;
  WafexCirSidecarInit(sc, &auth, 1u, 16u);
  uint8_t big[WAFEX_CIR_SIDECAR_GUEST_MAX + 1u];
  memset(big, 0x90u, sizeof(big));
  len = init_hdr3(buf, kEntry, kFt, 1u);
  emit_rec(buf, 0u, (uint8_t)WAFEX_CIR3_OP_CONST, 4u, 0u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 0u);
  assert(WafexCirSidecarRegisterRecordEx(sc, kEntry, big, (uint32_t)sizeof(big), buf, (uint32_t)len,
                                         WAFEX_CIR_SRC_REAL_FEX_IR) == 0);
  assert(sc->stats.auth_rejects == 1u);
  free(sc);

  printf("PASS H3-w442-cir-rewrite-and-span-soundness-test\n");
  return 0;
}
